// main/demo_playback.c —— 本地轮播(推流空闲时自动接管)。
// 片源:flash 内嵌 438 帧 120×120 JPEG(playback_frames.bin,CMake EMBED_FILES),
// tjpgd(LVGL 自带,ChaN 许可头保留)流式解码 → 一条 MCU 行攒满 → v2 同款
// 「整宽单行一次 draw、只写偶数屏行」落屏——与推流观感一致,不占画布不抢堆。
#include "demo.h"
#include "qwen_rt.h"
#include "bsp_display.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_lcd_panel_ops.h"
#include <string.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
// 爵门 UI 终版 2026-11-24:底图改为运行时生成、图标换 12 枚小蒙版(省 38.4KB 底图 + 12KB 图标)
#include "pb_ui_icons.h"

extern const unsigned char playback_frames_start[] asm("_binary_playback_frames_bin_start");
extern const unsigned char playback_frames_end[]   asm("_binary_playback_frames_bin_end");
extern const unsigned char idle240_start[] asm("_binary_idle240_bin_start");   // 待机 240 档(天机打包)
extern const unsigned char idle240_end[]   asm("_binary_idle240_bin_end");

#include "tjpgd/tjpgd.h"   // vendored 自 LVGL(ChaN tjpgd R0.03,许可头保留)
#include "lvgl.h"         // 仅为取 16px CJK 字模渲染 UI 文字层(爵爷 2026-11-20 分层令)

#define PB_W 240                       // 屏 240
#define SRC_W 120                      // 8 片源帧 120x120(横纵各 2x 全行上屏)
#define PB_FPS 20        // 爵爷新设计:目标 20fps,能更高则放开
#define PB_POOL 4096                      // lv_tjpgd 同款工作区规格
#define PB_SAVER_N 10                     // 屏保十片(容器 0..9;爵爷 11-27:去手指段加 1124 三段)
#define PB_IDLE_MS 120000                 // 无操作 120s 回屏保
#define PB_DIM_MS 20000                   // 爵爷 2026-11-25 令:待机闲 20s 降背光省电
#define PB_DIM_PCT 25                     // 降后亮度百分比(LED 微亮仍可见)

static uint8_t s_pool[PB_POOL];           // tjpgd 表+MCU 工作区
static int s_frame = -1;                 // -1 = 尚未起播,下一 tick 从 0 起
static int64_t s_next_us;
static esp_lcd_panel_handle_t s_panel;

// —— UI 叠加层(爵爷 2026-11-20 令:全屏立绘打底,侧边按钮,文字叠其上) ——
// 同管线行合成:立绘行写完 s_row16 后覆写 UI 像素,单写者不添线程,零堆占用。
// 坐标皆 120 宽逻辑系(与立绘同随 2 倍放大上屏)。
static uint8_t s_uicv[22 * 120];       // 顶部文字带 2.6KB:A4 索引 0..15,预填 1=暗灰底条;20px 字须 22 行
static bool s_ui_ready;

static void pb_ui_init(void) {         // 文字带字模一次性预渲染(与 ds_page_blit 同法)
    extern const lv_font_t yumenBold17;   // 爵爷 2026-11-20 令:换粗体17px/bpp4
    const lv_font_t *ft = &yumenBold17;
    memset(s_uicv, 1, sizeof(s_uicv));               // 暗灰底条压住立绘,提字可读
    const char *p = "立绘·分层";   // 粗体20px,5字100px 合120逻辑宽
    int x = 4;
    while (*p && x < 116) {   // 7字×20px=140 放120宽:改字数见下
        uint32_t cp = (const unsigned char)*p++;
        if (cp >= 0xE0) {
            if (cp >= 0xF0 && p[0] && p[1] && p[2]) {
                cp = ((cp & 7) << 18) | ((uint32_t)(p[0] & 0x3F) << 12) |
                     ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
                p += 3;
            } else if (p[0]) {
                cp = ((cp & 0xF) << 12) | ((uint32_t)(p[0] & 0x3F) << 6) | (p[1] & 0x3F);
                p += 2;
            }
        } else if (cp >= 0xC0 && p[0]) {
            cp = ((cp & 0x1F) << 6) | (*p++ & 0x3F);
        }
        lv_font_glyph_dsc_t g = {0};
        if (!lv_font_get_glyph_dsc(ft, &g, cp, 0) || g.is_placeholder) { x += 16; continue; }

        // 2026-11-20 真修:raw 位图正门是 lv_font_get_glyph_static_bitmap;
        // lv_font_get_glyph_bitmap 内部必清 raw 位、走画布路,传 NULL 即 0x10 Load fault
        const uint8_t *bm = (const uint8_t *)lv_font_get_glyph_static_bitmap(&g);
        if (bm && g.format == LV_FONT_GLYPH_FORMAT_A4) {   // 粗体20/bpp4:A4
            int by = (22 - (int)g.box_h) / 2;     // 22 行带内垂直居中
            for (int gy = 0; gy < g.box_h; gy++) {
                int py = by + gy;
                if (py < 0 || py >= 22) continue;
                for (int gx = 0; gx < g.box_w; gx++) {
                    int px = x + g.ofs_x + gx;
                    if (px < 0 || px >= 120) continue;
                    uint32_t bit = (uint32_t)(gy * g.box_w + gx) * 4;   // 4bit/px,高半字节先
                    int val = (bm[bit >> 3] >> (4 - (bit & 7))) & 0xF;
                    if (val) s_uicv[py * 120 + px] = (uint8_t)val;
                }
            }
        }
        x += g.adv_w >> 4;                                // adv_w 为 1/16 像素
    }
    s_ui_ready = true;
}

// 行合成:立绘行已就位,UI 像素覆写其上(天然层级:按钮/文字在上,立绘打底)
static void pb_ui_overlay(int ly, uint16_t *row16) {
    static uint16_t gray16[16];                 // A4 16级灰线性表,首用懒建
    if (!gray16[15]) for (int i = 0; i < 16; i++) {
        int v = i * 255 / 15;
        gray16[i] = __builtin_bswap16((uint16_t)(((v * 31 / 255) << 11) |
                                                 ((v * 63 / 255) << 5) | (v * 31 / 255)));
    }
    const uint16_t *gray = gray16;
    (void)0;
    if (ly < 22) {                                       // 文字带整条覆写(含暗灰底)
        for (int lx = 0; lx < 120; lx++) {
            uint16_t v = gray[s_uicv[ly * 120 + lx]];
            row16[2 * lx] = v; row16[2 * lx + 1] = v;
        }
    }
    for (int i = 0; i < 3; i++) {                        // 侧边三按钮(逻辑 x96..119=屏 x192..239)
        int top = 20 + i * 32, bot = top + 23;           // 框 y:20..43/52..75/84..107,白边 1 逻辑px
        if (ly < top || ly > bot) continue;
        for (int lx = 96; lx <= 119; lx++) {
            bool edge = (ly == top || ly == bot || lx == 96 || lx == 119);
            uint16_t v = edge ? __builtin_bswap16(0xFFFF) : 0;
            row16[2 * lx] = v; row16[2 * lx + 1] = v;
        }
    }
}

typedef struct { const uint8_t *p, *end; } pb_src_t;

static size_t pb_infunc(JDEC *jd, uint8_t *buf, size_t nbyte) {
    pb_src_t *s = jd->device;
    size_t n = (size_t)(s->end - s->p);
    if (n > nbyte) n = nbyte;
    if (buf) memcpy(buf, s->p, n);
    s->p += n;
    return n;
}

// —— 爵爷新设计 2026-11-22 二:8 片首尾相连轮播(旧待机片不显) ——
// 源帧 120x120 q8,横纵各 2x 全行上屏(屏 y0..239);下部 y240..319 桌面静态图。20fps。
// 16 源行=32 屏行 条带(15.36KB)。双缓冲交替:填 B 期间 A 在传,draw(B) 开头 IDF 自动 drain A,
// 消除「同一缓冲被下一次事务抢读」——此双缓冲防抢读,与旧立绘帧双缓冲(治撕裂)不同事。
static uint16_t s_stripbuf[2][32 * PB_W];
static int s_bb;
static bool s_desk_done;                         // 下部桌面图已贴
static volatile bool s_bub_force;                 // 出字方要求强贴一次(不靠一次性 dirty)
void demo_playback_bubble_refresh(void) { s_bub_force = true; }

// ── 台词卡分页(爵爷 2026-11-24 令:假流式,翻到末页停住) ──
// 只存偏移量不存指针:t 每帧由 s_msg 重填,指针跨帧失效。
static int  s_card_off;                           // 本页起点(相对 t)
static int  s_card_adv;                           // 本屏推进字节数
static bool s_card_more;                          // 后面还有
// v1.4 长按连翻:页历史栈,UP=上一页(pop),DOWN=下一页(push)。上限 48 页(1024B 文本最多 ~50 页)。
#define PB_CARD_HIST 48
static int  s_card_hist[PB_CARD_HIST];
static int  s_card_hist_n;
int  demo_playback_card_adv(void)   { return s_card_adv; }
bool demo_playback_card_more(void)  { return s_card_more; }
void demo_playback_card_reset(void) {
    s_card_off = 0; s_card_adv = 0; s_card_more = false; s_bub_force = true;
    s_card_hist_n = 0;
}
void demo_playback_card_next_page(void) {
    if (!s_card_more || s_card_adv <= 0) return;
    if (s_card_hist_n < PB_CARD_HIST) s_card_hist[s_card_hist_n++] = s_card_off;
    s_card_off += s_card_adv;
    s_card_adv = 0;
    s_card_more = false;
    s_bub_force = true;
}
// v1.4:上一页(长按 UP)。弹栈回上一偏移;栈空(首页)不动。
void demo_playback_card_prev_page(void) {
    if (s_card_hist_n <= 0) return;
    s_card_off = s_card_hist[--s_card_hist_n];
    s_card_adv = 0;
    s_card_more = false;
    s_bub_force = true;
}
// 2026-11-24:台词卡改逐行取墨,不再建 13.2KB 画布;此入口保留给 deepseek.c/demo_stream.c,
// 语义改为「归还时重贴一次」。上云期省下的 13.2KB 现为常驻堆余量。
void demo_playback_msg_trim(bool free_it) { if (!free_it) s_bub_force = true; }
static int s_icon_sig = -1;                      // 选中/按下/状态签名,变则重贴静态层

static uint8_t s_rid;                            // 当前片号
static uint8_t s_ropen;                          // 片已开
static uint32_t s_roff, s_rsz;                   // 当前片在容器内偏移/尺寸
static int s_mode;                               // 0=屏保八片连播,1=待机动态段循环
static int s_pending_mode = -1;                  // 待切目标态(由 tick 执行,避免持锁时延)
static bool s_pending_faded;                     // 本次切态已淡出过(2026-12-02 闪烁/卡死修:失败重试勿反复 100→0 闪背光)
static int s_pending_retry;                      // 拿锁失败次数:超 25 拍放弃切态抬亮,免长时间黑屏
static bool s_fade_in;                           // 新片首帧写完後升回背光
static bool s_dimmed;                            // 真=背光已降至 PB_DIM_PCT(省电)
static bool s_base_again;                        // 进待机後第二 tick 再贴一次底图(键致 LVGL flush 会吞掉首贴)
static int64_t s_act_us;                         // 末次按键活动时刻
static int64_t s_swallow_us;                     // 唤醒后吞键窗口(只针对唤醒那一次按键)
static int     s_wake_btn = -1;                  // 触发唤醒的键;-1=无待吞
static bool s_hold;                              // 真=暂停 120s 计时(对话/文字页中)
static volatile bool s_playback_paused;          // 七轮:TTS/对话期真正停播片(不解码/不读flash/不刷屏)
void demo_playback_pause(bool on) { s_playback_paused = on; }
static volatile bool s_page;                     // 真=全屏文字页在身:立绘歇笔(爵爷 2026-11-23 裁①)

// tjpgd B,G,R → RGB565 → 屏大端
static inline uint16_t pb565(const uint8_t *p) {
    uint16_t r5 = (uint16_t)(((uint32_t)p[2] * 31 + 127) >> 8);
    uint16_t g6 = (uint16_t)(((uint32_t)p[1] * 63 + 127) >> 8);
    uint16_t b5 = (uint16_t)(((uint32_t)p[0] * 31 + 127) >> 8);
    return __builtin_bswap16((uint16_t)((r5 << 11) | (g6 << 5) | b5));
}

static int s_srow0;                              // 条带起始源行
static int s_ty0;                                // 本帧目标起始屏行(屏保 0,待机动带 90)
static int s_dup;                                // 1=原尺寸 1:1(240 档),2=横纵各 2x(120 档)
// —— 爵门 UI 终版(2026-11-24 落地;依据 Docs/ui-design-1123/UI新版设计说明-Agent落地施工规范-2026-11-23.md)——
// 分层:立绘区 y0..239 由 JPEG 直写,顶栏 5 枚图标在解码回调里合成;
//       吧台区 y240..319 全部运行时生成(省 38.4KB 底图),台词卡与右列图标同层合成。
#define UI_CARD_X   3
#define UI_CARD_Y   246
#define UI_CARD_W   207
#define UI_CARD_H   72
#define UI_TX       8
#define UI_TW       197
#define UI_LINES    3
#define UI_CELL     17
#define UI_H1       16
#define UI_LH_T     210         // 行距 21px:不换字号,用底部余量换首行硬净空
#define UI_H1_T     160         // 单行墨迹高 16.0px
#define UI_BASE_ASC   13          // 17px 字模压行后的共用基线(沿用 2026-11-25 实机观感)
// 规范第 2 节色值(RGB565 原生值);写入行缓冲(小端)前统一 sw()
#define C_BAR_HL      0x49A4   // #4C3526 木沿受光
#define C_BAR_EDGE    0x3943   // #3E2A1E 木沿主体
#define C_BAR_GROOVE  0x1040   // #120A06 物理沟槽
#define C_BAR_WALL    0x1081   // #16100D 护木墙板
#define C_BAR_SEAM    0x18A2   // #1F1611 竖板缝
#define C_CARD_BG     0x2966   // #2B2E33 卡底
#define C_FRAME_IDLE  0x49C6   // 卡内框·未聚焦
#define C_FRAME_FOC   0xCD04   // 卡内框·聚焦黄铜
#define C_ACTIVE      0xFE62   // 交互活跃(暖金)
#define C_TXT_USER    0xFE62   // 用户发言暖金
#define C_TXT_AGENT   0xEF3B   // Agent 象牙白
#define C_ICON_IDLE   0xCDF5   // 待机图标
#define C_ICON_BAT    0xCE9B   // 电池
#define C_ICON_VOL    0xD6FD   // 音量符号
#define C_ICON_SPK    0xE77E   // 喇叭
#define C_ST_REC      0xFB8E   // 录音珊瑚红
#define C_ST_ASR      0x3DFF   // 识别冰青
#define C_ST_THINK    0xFE62   // 思考琥珀
#define C_ST_ANSWER   0x6F36   // 回答薄荷绿
#define C_HILITE      0xFE62   // 焦点暖金
#define C_ICON_NEWS_OFF 0x632C // 新闻未激活:暗灰报纸 #626564(爵爷令:禁红)
#define C_ICON_NEWS_X   0x9CD4 // 未激活角标 X:中灰 #9C9AA4(与 app 灰字同族)

static inline uint16_t sw(uint16_t v) { return __builtin_bswap16(v); }

static inline uint16_t pb_dim565(uint16_t c) {          // 呼吸暗档:RGB 各半,仍在 RGB565 网格内
    return (uint16_t)((((c >> 11) & 31) / 2 << 11) | (((c >> 5) & 63) / 2 << 5) | ((c & 31) / 2));
}

// 单行图标合成:按图标自带 w/h(混尺寸),颜色运行时给
static void pb_blit_icon(int y, uint16_t *row, const pb_icon_t *ic, int ix, int iy, uint16_t col) {
    int ly = y - iy;
    if (!ic || ly < 0 || ly >= ic->h) return;
    int cr = ((col >> 11) & 31) * 255 / 31, cg = ((col >> 5) & 63) * 255 / 63, cb = (col & 31) * 255 / 31;
    const uint8_t *m = ic->a8 + (size_t)ly * ic->w;
    for (int lx = 0; lx < ic->w; lx++) {
        int a = m[lx];
        if (!a) continue;
        int px = ix + lx;
        if (px < 0 || px >= PB_W) continue;
        if (a == 255) { row[px] = sw((uint16_t)(((cr * 31 / 255) << 11) | ((cg * 63 / 255) << 5) | (cb * 31 / 255))); continue; }
        uint16_t d = __builtin_bswap16(row[px]);
        int dr = ((d >> 11) & 31) * 255 / 31, dg = ((d >> 5) & 63) * 255 / 63, db = (d & 31) * 255 / 31;
        int nr = (dr * (255 - a) + cr * a) / 255, ng = (dg * (255 - a) + cg * a) / 255, nb = (db * (255 - a) + cb * a) / 255;
        row[px] = sw((uint16_t)(((nr * 31 / 255) << 11) | ((ng * 63 / 255) << 5) | (nb * 31 / 255)));
    }
}

// 焦点细框:1px,画在图标外 1px;四角斜切 2px 近似圆角
static void pb_focus_box(int y, uint16_t *row, int x0, int y0, int w, int h) {
    int ly = y - y0;
    if (ly < 0 || ly >= h) return;
    const int r = 2;
    for (int lx = 0; lx < w; lx++) {
        bool on = (ly == 0 || ly == h - 1 || lx == 0 || lx == w - 1);
        if (!on) continue;
        bool cut = (lx < r && ly < r && lx + ly < r) ||
                   (lx >= w - r && ly < r && (w - 1 - lx) + ly < r) ||
                   (lx < r && ly >= h - r && lx + (h - 1 - ly) < r) ||
                   (lx >= w - r && ly >= h - r && (w - 1 - lx) + (h - 1 - ly) < r);
        if (cut) continue;
        int px = x0 + lx;
        if (px >= 0 && px < PB_W) row[px] = sw(C_HILITE);
    }
}

// 顶栏(立绘区):电池 24x12 @6,5;− 14 @176,6;喇叭 14 @197,6;+ 14 @218,6
static void pb_top_row(int y, uint16_t *row) {
    int sel = demo_stream_icon_sel();
    bool pr = demo_stream_icon_pressed();
    pb_blit_icon(y, row, &PB_UI_BATTERY, 6, 5, C_ICON_BAT);
    {   // 电池按电量填充(爵爷 2026-11-29);读数缓存 1s:I2C 每行读会拖垮播片
        static int s_soc_cached = -1;
        static int64_t s_soc_next_us;
        if (esp_timer_get_time() >= s_soc_next_us) {
            extern int bsp_battery_soc(void);
            s_soc_cached = bsp_battery_soc();
            s_soc_next_us = esp_timer_get_time() + 60000000;   // 60s 读一次(爵爷口径)
        }
        int soc = s_soc_cached;
        if (soc >= 85) soc = 100;                     // 85% 以上按满格画
        if (soc > 0) {
            int ly2 = y - 5;                          // 图标内行
            if (ly2 >= 3 && ly2 <= 8) {               // lucide 电芯内部行(内孔 y3..8)
                int fill = (12 * soc) / 100;          // 内宽 12px(蒙版 x4..15),不盖外框/极耳
                for (int i = 0; i < fill; i++) {
                    int px = 6 + 4 + i;
                    if (px < PB_W) row[px] = sw(C_ICON_BAT);
                }
            }
        }
    }
    pb_blit_icon(y, row, &PB_UI_SPEAKER, 197, 6, C_ICON_SPK);
    pb_blit_icon(y, row, &PB_UI_VOLM, 176, 6, (sel == UI_FOC_VOLM) ? (pr ? C_ST_REC : C_HILITE) : C_ICON_VOL);
    pb_blit_icon(y, row, &PB_UI_VOLP, 218, 6, (sel == UI_FOC_VOLP) ? (pr ? C_ST_REC : C_HILITE) : C_ICON_VOL);
    if (sel == UI_FOC_VOLM) pb_focus_box(y, row, 175, 5, 16, 16);
    if (sel == UI_FOC_VOLP) pb_focus_box(y, row, 217, 5, 16, 16);
    // item85(2026-12-03 爵士爷令):定时播报报纸入口暂时隐藏——入口不画不聚焦,
    // 功能代码保留;恢复时把本段 if(0) 去掉并把 UI_FOC_* 回滚。
#if 0
    {   // 2026-12-02 爵爷终定:第六轮转项=右上 x213,y26 音量簇下的报纸(不分上下栏)。
        // 选中(sel==UI_FOC_NEWS)加暖金焦点框,OK 单击切 NVS;本体右下勾/X 随开关态;底部不再重复画。
        bool nw = demo_stream_news_on();
        pb_blit_icon(y, row, &PB_UI_NEWS, 213, 26, nw ? C_TXT_AGENT : C_ICON_NEWS_OFF);
        pb_blit_icon(y, row, nw ? &PB_UI_NEWS_CHK : &PB_UI_NEWS_X, 232, 44,
                     nw ? C_ST_ANSWER : C_ICON_NEWS_X);
        if (sel == UI_FOC_NEWS) pb_focus_box(y, row, 212, 25, 26, 26);
    }
#endif
}

// ── 台词卡文字:先折行成最多 3 行,再逐扫描行取墨迹(不建画布,省 14.9KB 堆) ──
typedef struct { const char *p; int bytes; int w; int vtop; int vbottom; } pb_line_t;

static int pb_utf8(const char *s, uint32_t *cp) {          // 返回码位字节数
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) { *cp = c; return 1; }
    if (c >= 0xF0 && s[1] && s[2] && s[3]) {
        *cp = ((uint32_t)(c & 7) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
              ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        return 4;
    }
    if (c >= 0xE0 && s[1] && s[2]) {
        *cp = ((uint32_t)(c & 0xF) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
        return 3;
    }
    if (c >= 0xC0 && s[1]) { *cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F); return 2; }
    *cp = c; return 1;
}

static pb_line_t pb_line_make(const char *line_p, const char *p, int line_w, int vt, int vb) {
    if (vt == 127) { vt = 0; vb = UI_H1 - 1; }       // 空行/全缺字:按标准行高占位
    return (pb_line_t){ line_p, (int)(p - line_p), line_w, vt, vb };
}

static int pb_layout(const char *txt, int max_w, pb_line_t *out, int max_lines, int *adv) {
    extern const lv_font_t yumenBold17;
    const lv_font_t *ft = &yumenBold17;
    int n = 0, line_w = 0;
    int vt = 127, vb = -128;                         // 本行实际墨迹相对行顶的上下界
    const char *p = txt, *line_p = txt;
    while (*p && n < max_lines) {
        if (*p == '\n') {
            out[n++] = pb_line_make(line_p, p, line_w, vt, vb);
            p++; line_p = p; line_w = 0; vt = 127; vb = -128;
            continue;
        }
        uint32_t cp = 0;
        int len = pb_utf8(p, &cp);
        lv_font_glyph_dsc_t g = {0};
        bool ok = lv_font_get_glyph_dsc(ft, &g, cp, 0) && !g.is_placeholder;
        int gadv = ok ? g.adv_w : 8;                 // LVGL9:adv_w 已是像素
        if (line_w + gadv > max_w && line_w > 0) {   // 折行:本行到此为止,当前字留给下一行
            out[n++] = pb_line_make(line_p, p, line_w, vt, vb);
            if (n >= max_lines) break;
            line_p = p; line_w = 0; vt = 127; vb = -128;
            continue;
        }
        if (ok) {
            int gt = UI_BASE_ASC - (int)g.ofs_y - (int)g.box_h;
            int gb = UI_BASE_ASC - (int)g.ofs_y - 1;
            if (gt < vt) vt = gt;
            if (gb > vb) vb = gb;
        }
        line_w += gadv; p += len;
    }
    if (n < max_lines) out[n++] = pb_line_make(line_p, p, line_w, vt, vb);
    if (adv) *adv = (int)(p - txt);                  // 本屏推进字节数,供翻页
    return n;
}

// 逐字形取 4bit 墨迹合成:字形盒垂直居中于行盒(与旧画布同法)
static void pb_text_row(int y, uint16_t *row, const pb_line_t *ln, int n,
                        int sx, int block_top, bool center_each, uint16_t col) {
    extern const lv_font_t yumenBold17;
    const lv_font_t *ft = &yumenBold17;
    int cr = ((col >> 11) & 31) * 255 / 31, cg = ((col >> 5) & 63) * 255 / 63, cb = (col & 31) * 255 / 31;
    for (int i = 0; i < n; i++) {
        int top = block_top + (i * UI_LH_T) / 10;
        int x = center_each ? UI_CARD_X + (UI_CARD_W - ln[i].w) / 2 : sx;
        const char *p = ln[i].p;
        int left = ln[i].bytes;
        while (left > 0) {
            uint32_t cp = 0;
            int len = pb_utf8(p, &cp);
            if (len > left) break;
            lv_font_glyph_dsc_t g = {0};
            if (lv_font_get_glyph_dsc(ft, &g, cp, 0) && !g.is_placeholder) {
                // 基线对齐(2026-11-25):字形盒不再逐个居中——标点盒小会被悬半空,
                // 显如大小不一。字模 ascent=line_height(33)−base_line(10)=23,全行共用基线。
                int by = top + UI_BASE_ASC - (int)g.ofs_y - (int)g.box_h;
                int gy = y - by;
                if (gy >= 0 && gy < (int)g.box_h) {
                    const uint8_t *bm = (const uint8_t *)lv_font_get_glyph_static_bitmap(&g);
                    if (bm && g.format == LV_FONT_GLYPH_FORMAT_A4) {
                        for (int gx = 0; gx < (int)g.box_w; gx++) {
                            int px = x + g.ofs_x + gx;
                            if (px < 0 || px >= PB_W) continue;
                            uint32_t bit = (uint32_t)(gy * g.box_w + gx) * 4;
                            int a = (bm[bit >> 3] >> (4 - (bit & 7))) & 0xF;
                            if (!a) continue;
                            int al = a * 17;
                            uint16_t d = __builtin_bswap16(row[px]);
                            int dr = ((d >> 11) & 31) * 255 / 31, dg = ((d >> 5) & 63) * 255 / 63, db = (d & 31) * 255 / 31;
                            int nr = (dr * (255 - al) + cr * al) / 255, ng = (dg * (255 - al) + cg * al) / 255,
                                nb = (db * (255 - al) + cb * al) / 255;
                            row[px] = sw((uint16_t)(((nr * 31 / 255) << 11) | ((ng * 63 / 255) << 5) | (nb * 31 / 255)));
                        }
                    }
                }
                x += g.adv_w;                              // LVGL9:adv_w 已是像素,勿再右移 4
            } else x += 8;
            p += len; left -= len;
        }
    }
}

// 台词卡一次重贴的只读视图。原实现每根扫描线都重新复制/折行整句(80 次/帧),
// 流式字幕刷新频繁时会白烧 CPU;现每次 pb_desk_blit 只排版一次,各行只取墨迹。
// 2026-11-30 方案A:text 不再自持 1024 副本,改指针直取 demo_stream_ui_text_ref
// (正文态=s_msg 本体,静态 1024);lines[].p 随之指入同一文本,
// 有效期=本次 pb_desk_blit 内(prepare 与 row 同锁同 tick,文本异步变只致单帧花屏)。
static struct {
    bool valid;
    const char *text;
    pb_line_t lines[UI_LINES];
    int n, x, top;
    bool center_each;
    uint16_t color;
} s_card_view;

// 按本页真实字形墨迹动态垂直居中。17px 中文字形实际高度常见 16–19px,
// 只看名义行高会把首行顶到卡框;vtop/vbottom 由 pb_layout 逐字统计。
static int pb_card_text_top(const pb_line_t *ln, int n) {
    const int pitch = UI_LH_T / 10;
    const int inner_top = 3;                         // 避开 1px 内框与圆角
    const int inner_bottom = UI_CARD_H - 4;          // 含底边前留白,69 以内
    int minv = 999, maxv = -999;
    for (int i = 0; i < n; i++) {
        int base = i * pitch;
        if (base + ln[i].vtop < minv) minv = base + ln[i].vtop;
        if (base + ln[i].vbottom > maxv) maxv = base + ln[i].vbottom;
    }
    int content_h = maxv - minv + 1;
    int avail_h = inner_bottom - inner_top + 1;
    int visual_top = inner_top + (avail_h - content_h) / 2 + 2;   // 用户实证首行顶:中心下移 2px,底界仍由动态量算兜住
    return UI_CARD_Y + visual_top - minv;
}

static void pb_card_prepare(void) {
    s_card_view.valid = false;
    const char *txt = demo_stream_ui_text_ref();
    if (!txt[0]) return;
    s_card_view.text = txt;
    if (s_card_off > 0 && s_card_off >= (int)strlen(txt)) s_card_off = 0;   // 游标越界:回首页

    uint16_t tcol = C_TXT_AGENT;
    switch (demo_stream_ui_tone()) {
    case 1: tcol = C_TXT_USER;  break;
    case 2: tcol = C_ST_REC;    break;
    case 3: tcol = C_ST_ASR;    break;
    case 4: tcol = C_ST_THINK;  break;
    case 5: tcol = C_ST_REC;    break;
    default: break;
    }
    int n = pb_layout(txt + s_card_off, UI_CARD_W - 2 * UI_TX,
                      s_card_view.lines, UI_LINES, &s_card_adv);
    s_card_more = (txt[s_card_off + s_card_adv] != 0);
    s_card_view.n = n;
    s_card_view.color = tcol;
    s_card_view.top = pb_card_text_top(s_card_view.lines, n);
    s_card_view.x = (n > 1) ? UI_CARD_X + UI_TX
                            : UI_CARD_X + (UI_CARD_W - s_card_view.lines[0].w) / 2;
    s_card_view.center_each = (demo_stream_ui_state() == 0);   // 待机引导逐行居中;答话多行仍左对齐便读
    s_card_view.valid = true;
}

// 台词卡:底 207×72 R3 + 1px 内框(未聚焦/聚焦/活跃三档) + 文字与内联图标
static void pb_card_row(int y, uint16_t *row) {
    int ly = y - UI_CARD_Y;
    if (ly < 0 || ly >= UI_CARD_H) return;
    int st = demo_stream_ui_state();                       // 0待机 1录音 2识别 3用户 4思考 5回答
    bool active = (st == 1 || st == 2 || st == 4);
    bool foc = (demo_stream_icon_sel() == UI_FOC_CARD);    // ③ 台词卡/Mic
    uint16_t frame = active ? C_ACTIVE : (foc ? C_FRAME_FOC : C_FRAME_IDLE);
    for (int x = 0; x < UI_CARD_W; x++) {
        int px = UI_CARD_X + x;
        if (px >= PB_W) break;
        int cut = 0;
        if (ly < 3) cut = 3 - ly;
        else if (ly >= UI_CARD_H - 3) cut = 3 - (UI_CARD_H - 1 - ly);
        if (x < cut || x >= UI_CARD_W - cut) continue;
        bool ring = (ly == 1 || ly == UI_CARD_H - 2 || x == 1 || x == UI_CARD_W - 2);
        row[px] = sw(ring ? frame : C_CARD_BG);
    }
    if (s_card_view.valid) {
        pb_text_row(y, row, s_card_view.lines, s_card_view.n,
                    s_card_view.x, s_card_view.top, s_card_view.center_each, s_card_view.color);
    }
}

// 吧台区(y240..319):色带 + 竖板缝 + 台词卡 + 右列展开/齿轮
static void pb_bottom_row(int y, uint16_t *row) {
    int ly = y - 240;
    if (ly < 0 || ly >= 80) return;
    uint16_t c = (ly == 0) ? C_BAR_HL : (ly <= 3) ? C_BAR_EDGE : (ly == 4) ? C_BAR_GROOVE : C_BAR_WALL;
    for (int x = 0; x < PB_W; x++) row[x] = sw(c);
    if (ly >= 6) for (int x = 14; x < PB_W; x += 34) row[x] = sw(C_BAR_SEAM);
    pb_card_row(y, row);
    int sel = demo_stream_icon_sel();
    bool pr = demo_stream_icon_pressed();
    pb_blit_icon(y, row, &PB_UI_CHEV, 213, 252, (sel == UI_FOC_CHEV) ? (pr ? C_ST_REC : C_HILITE) : C_ICON_IDLE);
    pb_blit_icon(y, row, &PB_UI_GEAR, 213, 288, (sel == UI_FOC_GEAR) ? (pr ? C_ST_REC : C_HILITE) : C_ICON_IDLE);
    if (sel == UI_FOC_CHEV) pb_focus_box(y, row, 212, 251, 26, 26);
    if (sel == UI_FOC_GEAR) pb_focus_box(y, row, 212, 287, 26, 26);
}

static int pb_outfunc(JDEC *jd, void *bitmap, JRECT *rect) {
    const uint8_t *bmp = (const uint8_t *)bitmap;
    int w = rect->right - rect->left + 1;
    for (int y = rect->top; y <= rect->bottom; y++) {
        const uint8_t *src = bmp + (size_t)(y - rect->top) * w * 3;
        uint16_t *buf = s_stripbuf[s_bb];
        uint16_t *r0 = buf + (size_t)(s_dup * (y - s_srow0)) * PB_W + (size_t)rect->left * s_dup;
        for (int x = 0; x < w; x++) {
            uint16_t v = pb565(src + x * 3);
            r0[s_dup * x] = v;
            if (s_dup == 2) { r0[2 * x + 1] = v; r0[PB_W + 2 * x] = v; r0[PB_W + 2 * x + 1] = v; }
        }
        if (s_dup == 1) pb_top_row(s_ty0 + y, r0 - (size_t)rect->left);  // 顶栏合成:r0 已偏移到本 MCU 块左缘
        if (rect->right == (int)jd->width - 1) {          // 本源行满:每 16 源行整块写一次
            int last = (y == (int)jd->height - 1);
            if ((y - s_srow0) == 15 || last) {
                int rows = s_dup * (y - s_srow0 + 1);

                esp_lcd_panel_draw_bitmap(s_panel, 0, s_ty0 + s_dup * s_srow0,
                                          PB_W, s_ty0 + s_dup * s_srow0 + rows, s_stripbuf[s_bb]);
                s_bb ^= 1;                       // 换缓冲:下一块填另一块,不与在途传输同缓冲
                s_srow0 = y + 1;
            }
        }
    }
    return 1;
}

void demo_playback_reset(void) {
    s_frame = -1; s_rid = 0; s_ropen = 0;
    s_pending_mode = -1; s_pending_faded = false; s_fade_in = false; s_dimmed = false;
    extern volatile bool g_lcd_flush_skip;
    g_lcd_flush_skip = false;                    // 退播:LVGL 恢复刷屏
    bsp_display_backlight(100);                  // 推流接回/退播:亮度必达满,防卡黑
}

// 背光淡变(爵爷准方案①):4 步 ×30ms ≈ 120ms,只动 LEDC,不碰屏数据
static void pb_bl_fade(int from, int to) {
    int step = (to > from) ? 25 : -25;
    for (int p = from; p != to; p += step) {
        bsp_display_backlight((uint8_t)p);
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    bsp_display_backlight((uint8_t)to);
}

// 模式内片序:屏保洗牌循环——0 号段恒打头,1..9 每轮 Fisher-Yates 重洗(爵爷 11-27 令:每次回屏保不同序);待机恒末片
static uint8_t s_perm[PB_SAVER_N] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 };  // 播放排列:s_perm[槽位]=片号
static void pb_shuffle(void) {
    s_perm[0] = 0;
    for (int i = 1; i < PB_SAVER_N; i++) s_perm[i] = (uint8_t)i;
    for (int i = PB_SAVER_N - 1; i > 1; i--) {
        int j = 1 + (int)(esp_random() % (uint32_t)i);
        uint8_t t = s_perm[i]; s_perm[i] = s_perm[j]; s_perm[j] = t;
    }
}
static int pb_next_clip(int r) {
    int slot = 0;
    for (int i = 0; i < PB_SAVER_N; i++) if (s_perm[i] == r) { slot = i; break; }
    if (++slot >= PB_SAVER_N) { pb_shuffle(); slot = 0; }   // 走完一轮:重洗回首(0 仍打头)
    return s_perm[slot];
}
static void pb_goto_clip(int r) { s_rid = (uint8_t)r; s_frame = 0; s_ropen = 0; }

// 爵爷令:任意键唤醒待机动态并重置 120s 计时
int demo_playback_mode(void) { return s_mode; }   // 0=屏保 1=待机
void demo_playback_touch(void) {
    s_act_us = esp_timer_get_time();
    if (s_dimmed && !s_fade_in && s_pending_mode < 0) {      // 降亮中被按:即时回升,不必等切态
        s_dimmed = false;
        bsp_display_backlight(100);
    }
}
void demo_playback_hold(bool on) { s_hold = on; }  // 对话/文字页期间停计时
void demo_playback_page(bool on) {                // 调用者持 LVGL 锁;页/直写 ownership 同锁切换
    extern volatile bool g_lcd_flush_skip;
    s_page = on;
    g_lcd_flush_skip = !on;
    if (!on) { s_base_again = s_mode; s_desk_done = false; s_next_us = esp_timer_get_time(); }
}

// 全屏页在身时,任何直写路径都不得拿锁后继续画;锁内复核闭住切换竞态。
static bool pb_lock(uint32_t timeout) {
    if (!bsp_lvgl_lock(timeout)) return false;
    if (s_page) { bsp_lvgl_unlock(); return false; }
    return true;
}

// 2026-11-24 修:原来是无差别的 900ms 时间窗,唤醒后 0.9 秒内按 mic 一律被吞,
// 用户看到「按了没反应」。现只吞「唤醒那一次按键」的配对事件(CLICK/RELEASE),
// 它的按压一收尾即解封;换键或超 350ms 都立即放行,新的一按永远能进。
// 切态中(s_mode 尚未翻到 1):淡出 120ms + 贴底图 + 淡入 120ms,约 0.3~0.4s。
// 此间 mode 仍为 0,若一律吞键,就是「唤醒后马上按 mic 没反应」的第二条来路。
int demo_playback_pending(void) { return s_pending_mode; }

bool demo_playback_key_swallow(int btn, int ev) {
    if (s_wake_btn < 0) return false;
    if (esp_timer_get_time() >= s_swallow_us) { s_wake_btn = -1; return false; }
    if (btn != s_wake_btn) { s_wake_btn = -1; return false; }        // 不同键=新动作
    if (ev == BSP_BTN_CLICK || ev == BSP_BTN_RELEASE) s_wake_btn = -1; // 本次按压收尾后解封
    return true;
}

bool demo_playback_wake(int btn) {               // 返回真:本次按键仅作唤醒,页面勿再执行功能
    s_act_us = esp_timer_get_time();
    if (!s_mode && s_pending_mode < 0) {         // 屏保→待机:tick 内淡出再切
        s_pending_mode = 1; s_pending_faded = false; s_pending_retry = 0;
        s_wake_btn = btn;
        s_swallow_us = s_act_us + 350000;        // 350ms 兜底:CLICK 由按键任务迟合成
        return true;
    }
    return false;
}

// 定时新闻播报(2026-12-02):非按键来源强制亮屏——屏保中置切态,下个 tick 淡出切待机,
// 并刷新 s_act_us 防 120s 无操作又立刻回屏保。须在 stream_task 上下文调(同 tick)。
void demo_playback_wake_remote(void) {
    s_act_us = esp_timer_get_time();
    if (!s_mode && s_pending_mode < 0) { s_pending_mode = 1; s_pending_faded = false; s_pending_retry = 0; }
}

// 取容器内第 i 片:FPLY 串接 + FLYD 尾目录(u16 cnt + cnt×(u32 off,u32 size))
static bool pb_clip(uint8_t i, uint32_t *off, uint32_t *sz) {
    const uint8_t *blob = playback_frames_start;
    size_t size = (size_t)(playback_frames_end - playback_frames_start);
    static bool dir_ok; static uint8_t cnt; static uint32_t o[16], z[16];
    if (!dir_ok) {
        for (size_t k = size - 8; k >= 16; k--) {
            if (memcmp(blob + k, "FLYD", 4) == 0) {
                cnt = blob[k + 4] | (blob[k + 5] << 8);
                if (cnt > 16) cnt = 16;
                for (uint8_t j = 0; j < cnt; j++) {
                    memcpy(&o[j], blob + k + 8 + 8 * j, 4);
                    memcpy(&z[j], blob + k + 12 + 8 * j, 4);
                }
                break;
            }
        }
        dir_ok = true;
    }
    if (!cnt || i >= cnt) return false;
    *off = o[i]; *sz = z[i];
    return true;
}

// —— 待机档 240:FPLY 尾目录 cnt=2(段0 底图 JPEG 240x240,段1 动带 FPLY 240x46 52 帧) ——
static uint32_t s_bi_o, s_bi_s, s_bd_o, s_bd_s;
static const uint32_t *s_bd_tab; static const uint8_t *s_bd_data; static unsigned s_bd_n;
static bool s_bd_ready;
static bool pb_idle_locate(void) {
    if (s_bd_ready) return true;
    const uint8_t *b = idle240_start; size_t n = (size_t)(idle240_end - idle240_start);
    if (n < 32) return false;
    size_t k = n - 8;
    for (; k >= 16; k--) if (memcmp(b + k, "FLYD", 4) == 0) break;
    if (k < 16) return false;
    memcpy(&s_bi_o, b + k + 8, 4);  memcpy(&s_bi_s, b + k + 12, 4);
    memcpy(&s_bd_o, b + k + 16, 4); memcpy(&s_bd_s, b + k + 20, 4);
    const uint8_t *cb = b + s_bd_o;
    if (s_bd_s < 16 || memcmp(cb, "FPLY", 4) != 0) return false;
    s_bd_n = cb[6] | (cb[7] << 8);
    if (!s_bd_n) return false;
    s_bd_tab = (const uint32_t *)(cb + 12);           // 偏移相对帧数据基址
    s_bd_data = cb + 12 + 4 * s_bd_n;
    s_bd_ready = true;
    return true;
}

static bool pb_idle_base(void) {                     // 进待机态贴底图一次(1:1, y0..239)
    if (!pb_idle_locate()) return false;
    pb_src_t src = { idle240_start + s_bi_o, idle240_start + s_bi_o + s_bi_s };
    JDEC jd;
    s_dup = 1; s_ty0 = 0; s_srow0 = 0;
    bool ok = jd_prepare(&jd, pb_infunc, s_pool, sizeof(s_pool), &src) == JDR_OK &&
              jd.width == 240 && jd.height == 240 && jd_decomp(&jd, pb_outfunc, 0) == JDR_OK;
    if (!ok) ESP_LOGW("play", "idle base fail");
    return ok;
}

// 屏保底部(爵爷清单第 4 条)。屏保帧 120x120 放大两倍只铺 y0..239,吧台区 y240..319
// 从没人画过——若只画文字那一条,切换后上下的待机木纹会残留成「半截」。故整块 80 行刷黑再落字。
static void pb_saver_hint(void) {
    const int TY0 = 240, TH = 80;                     // 整块吧台区
    const int TY  = 271;                              // 240-319 区正中(80-18)/2;原 300 贴底(2026-11-25)
    for (int r = 0; r < TH; r += 32) {                // 32+32+16 三次,与 pb_desk_blit 同节奏
        int rows = (TH - r) < 32 ? (TH - r) : 32;
        uint16_t *buf = s_stripbuf[s_bb];
        for (int i = 0; i < rows; i++) {
            uint16_t *row = buf + (size_t)i * PB_W;
            for (int x = 0; x < PB_W; x++) row[x] = sw(0x0000);   // 纯黑,与屏保下方同色
            int y = TY0 + r + i;
            if (y >= TY && y < TY + 18) {
                static const char TXT[] = "任意键激活";            // 5 汉字×17=85px,x78 居中
                pb_line_t ln = { TXT, (int)sizeof(TXT) - 1, 5 * 17, 0, UI_H1 - 1 };
                pb_text_row(y, row, &ln, 1, 78, TY, false, C_TXT_AGENT);
            }
        }
        esp_lcd_panel_draw_bitmap(s_panel, 0, TY0 + r, 240, TY0 + r + rows, buf);
        s_bb ^= 1;
    }
}

static void pb_desk_blit(void) {                       // 吧台区 y240..319:全部运行时生成,调用者持 LVGL 锁
    pb_card_prepare();                                  // 本次 80 行共用同一份排版/文字视图
    for (int r = 0; r < 80; r += 32) {                 // 32+32+16 行
        int rows = (80 - r) < 32 ? (80 - r) : 32;
        uint16_t *buf = s_stripbuf[s_bb];              // 必用 s_bb:底图末条带仍在该缓冲在途,固定 0/1 会覆写它(y240 交界重叠之因)
        for (int i = 0; i < rows; i++) pb_bottom_row(240 + r + i, buf + (size_t)i * PB_W);
        esp_lcd_panel_draw_bitmap(s_panel, 0, 240 + r, 240, 240 + r + rows, buf);
        s_bb ^= 1;                                      // draw 开头 IDF drain 上一块,故下一块可安全换用另一缓冲
    }
}

static void pb_repaint_static(void) {                    // 选中/状态变:重贴 240 底图与桌面(含 icon)
    if (!s_panel) return;
    if (!pb_lock(200)) return;
    pb_idle_base();
    pb_desk_blit();
    bsp_lvgl_unlock();
}

// 只有卡上文字/秒数变(签名高位未动):只重贴吧台 80 行,不碰 240×240 底图。
// 爵爷 2026-11-25:读秒只该改数字,整图每秒重刷白占算力、和声音抢核。
static void pb_repaint_card(void) {
    if (!s_panel) return;
    if (!pb_lock(200)) return;
    pb_desk_blit();
    bsp_lvgl_unlock();
}

void demo_playback_restore(void) { pb_repaint_static(); }   // 退页即时整屏重贴(免残页)

bool demo_playback_tick(void) {
    int64_t now = esp_timer_get_time();
    // 推流独占屏(2026-11-28 条带 zlib 案):旋转 swap_xy+直写整屏,
    // playback 任何绘制都会按竖屏几何写错坐标撞 SPI——整体跳过。
    extern bool stream_video_active(void);
    if (stream_video_active()) return false;
    if (s_frame < 0) { s_frame = 0; s_next_us = now; }
    if (!s_panel) s_panel = bsp_display_panel();
    if (!s_panel) return false;
    if (s_page) return false;                    // ownership 只在 demo_playback_page() 同锁切换
    if (s_mode && !s_desk_done && pb_lock(50)) {    // 吧台区只在待机档;屏保由 pb_saver_hint 负责底部
        pb_desk_blit();
        s_desk_done = true;
        bsp_lvgl_unlock();
    }
    // 出字:重贴吧台区(台词卡)。s_bub_force 由出字方置,防一次性 dirty 在拿不到锁时丢失。
    if (s_desk_done && s_bub_force && pb_lock(50)) {
        s_bub_force = false;
        pb_desk_blit();
        bsp_lvgl_unlock();
    }
    if (!s_ui_ready) pb_ui_init();
    if (s_pending_mode >= 0) {                             // 切态:先淡出→换档→首帧後淡入
        // 从当前亮度淡出:屏保降亮期被新闻唤醒不先跳满 100 再灭(闪烁元凶之一)
        if (!s_pending_faded) { pb_bl_fade(s_dimmed ? PB_DIM_PCT : 100, 0); s_pending_faded = true; }
        bool done = false;
        if (s_pending_mode) {                               // 进待机:底图 1:1 贴满,再逐帧写动带
            if (pb_lock(200)) { s_mode = 1; pb_idle_base(); bsp_lvgl_unlock(); done = true; }
        } else { s_mode = 0; pb_shuffle(); pb_goto_clip(0); done = true; }
        if (done) { s_pending_mode = -1; s_pending_faded = false; s_pending_retry = 0; s_frame = 0; s_fade_in = true; s_base_again = s_mode;
                    s_desk_done = false; }   // 底部文案随模式变(屏保「任意键激活」),须重贴一次
        else if (++s_pending_retry > 25) {           // 500ms 内始终拿不到锁:放弃本次切态,抬亮防黑屏
            ESP_LOGW("play", "mode switch lock busy>25, abort fade-in");
            s_pending_mode = -1; s_pending_faded = false; s_pending_retry = 0;
            bsp_display_backlight(100);
            return false;
        } else { return false; }                     // 锁被占:保持黑场下轮再切;抬亮会与下拍淡出形成闪烁
    }
    if (s_mode && !s_hold && s_pending_mode < 0 && now - s_act_us > (int64_t)PB_IDLE_MS * 1000) { // 闲 120s:回屏保
        demo_stream_msg_clear();          // 爵爷 2026-11-24 令:进屏保即清台词卡,全屏文字页与历史不动
        s_pending_mode = 0; s_pending_faded = false; s_pending_retry = 0;
    }
    // 待机闲 20s 降背光省电(爵爷 2026-11-25 令);屏保首帧 fade-in 毕即降。
    // s_hold(对话/文字页)期间不降:对话中屏是人盯着看的。
    if (!s_dimmed && !s_hold && s_pending_mode < 0) {
        if ((s_mode && now - s_act_us > (int64_t)PB_DIM_MS * 1000) || (!s_mode && !s_fade_in)) {
            s_dimmed = true;
            bsp_display_backlight(PB_DIM_PCT);
        }
    }
    // 七轮:对话/TTS 期只停「播片帧解码」,UI/状态文本/切态照旧重绘;
    // 整帧早退会把「按住说话/识别中」等状态文本一起冻住。
    if (s_playback_paused) {
        if (s_mode) {
            int sig = demo_stream_ui_sig();
            if (sig != s_icon_sig) {
                bool sec_only = (s_icon_sig >= 0) && (((sig ^ s_icon_sig) >> 6) == 0);
                s_icon_sig = sig;
                if (sec_only) pb_repaint_card(); else pb_repaint_static();
            }
        }
        return false;
    }
    if (now < s_next_us) return false;
    s_next_us += 1000000 / PB_FPS;
    if (now - s_next_us > 3000000) s_next_us = now;

    if (s_mode) {                                         // 待机档:每帧只写动带 46 行(y90..135)
        int sig = demo_stream_ui_sig();                  // 选中/按下/六态/秒数 任一变化即重贴
        if (sig != s_icon_sig) {
            // 高位(选中/按下/状态)没变、只有秒数变 → 只重贴卡区,不重画整张底图
            bool sec_only = (s_icon_sig >= 0) && (((sig ^ s_icon_sig) >> 6) == 0);
            s_icon_sig = sig;
            if (sec_only) pb_repaint_card(); else pb_repaint_static();
        }
    }
    // 2026-11-27 对照实验:稳定基线后恢复 Qwen 会话期播片。
    // 若上行/TTS 退化,回退 pre-idle-anim-live 或 stable-accepted 存档。

    if (s_mode) {
        if (!pb_idle_locate()) return false;
        if (s_base_again) {                               // 次 tick 补贴底图:LVGL 因按键失效刷屏,会把首贴盖黑
            s_base_again = false;
            if (pb_lock(200)) { pb_idle_base(); bsp_lvgl_unlock(); }
        }
        if ((size_t)s_frame >= s_bd_n) s_frame = 0;
        uint32_t b0 = s_bd_tab[s_frame];
        uint32_t b1 = (s_frame + 1 < (int)s_bd_n) ? s_bd_tab[s_frame + 1]
                    : (uint32_t)(s_bd_s - (size_t)(s_bd_data - (idle240_start + s_bd_o)));
        if (b1 <= b0) return false;
        if (!pb_lock(200)) return false;
        int64_t bd0 = esp_timer_get_time();
        pb_src_t bsrc = { s_bd_data + b0, s_bd_data + b1 };
        JDEC bjd; bool bok = false;
        s_dup = 1; s_ty0 = 90; s_srow0 = 0;
        if (jd_prepare(&bjd, pb_infunc, s_pool, sizeof(s_pool), &bsrc) == JDR_OK &&
            bjd.width == 240 && bjd.height == 46)
            bok = jd_decomp(&bjd, pb_outfunc, 0) == JDR_OK;
        bsp_lvgl_unlock();
        if (s_fade_in) { s_fade_in = false; pb_bl_fade(0, 100); s_dimmed = false; }
        if (!bok) { ESP_LOGW("play", "idle f%d fail", s_frame); return false; }
        if ((s_frame % 20) == 0)
            ESP_LOGI("play", "idle frame=%d dec=%lldms", s_frame, (esp_timer_get_time() - bd0) / 1000);
        s_frame++;
        return true;
    }
    if (!s_ropen) {                                       // 开当前片
        bool okc = pb_clip(s_rid, &s_roff, &s_rsz);
        if (!okc) { s_rid = 0; okc = pb_clip(s_rid, &s_roff, &s_rsz); }
        if (!okc) return false;
        s_ropen = 1;
    }
    const uint8_t *blob = playback_frames_start;
    const uint8_t *cb = blob + s_roff;
    uint32_t cs = s_rsz;
    if (cs < 16 || memcmp(cb, "FPLY", 4) != 0) return false;
    unsigned frames = cb[6] | (cb[7] << 8);
    if (!frames) return false;
    if ((size_t)s_frame >= frames) {                      // 片尾:切下片(顺序,末片回首)
        s_frame = 0;
        s_rid = (uint8_t)pb_next_clip(s_rid);
        if (!pb_clip(s_rid, &s_roff, &s_rsz)) { s_rid = 0; pb_clip(s_rid, &s_roff, &s_rsz); }
        cb = blob + s_roff; cs = s_rsz;
        frames = cb[6] | (cb[7] << 8);
        if (!frames) { s_rid = 0; return false; }
    }
    const uint8_t *tab = cb + 12;                        // 偏移表相对帧数据基址
    const uint8_t *data = tab + 4 * frames;
    uint32_t o0 = *(const uint32_t *)(tab + 4 * s_frame);
    uint32_t o1 = (s_frame + 1 < (int)frames) ? *(const uint32_t *)(tab + 4 * (s_frame + 1))
                                              : (uint32_t)(cs - (size_t)(data - cb));
    if (o1 <= o0) return false;
    if (!pb_lock(200)) return false;                // 解码+写屏同在 LVGL 锁内(与立绘直写同法)
    int64_t d0 = esp_timer_get_time();
    pb_src_t src = { data + o0, data + o1 };
    JDEC jd;
    bool ok = false;
    if (jd_prepare(&jd, pb_infunc, s_pool, sizeof(s_pool), &src) == JDR_OK &&
        jd.width == SRC_W && jd.height == SRC_W) {
        s_dup = 2; s_ty0 = 0; s_srow0 = 0;
        ok = jd_decomp(&jd, pb_outfunc, 0) == JDR_OK;
    }
    bsp_lvgl_unlock();
    if (s_fade_in) { s_fade_in = false; pb_bl_fade(0, 100); s_dimmed = false; }   // 新片首帧已写完,再升亮(解败亦须抬亮,防卡黑)
    if (!ok) { ESP_LOGW("play", "f%d/%d fail", s_rid, s_frame); return false; }
    if (s_mode == 0 && !s_desk_done) {                    // 爵爷清单第 4 条:屏保首次画底部提示
        if (pb_lock(50)) { pb_saver_hint(); s_desk_done = true; bsp_lvgl_unlock(); }
    }
    if ((s_frame % 20) == 0)
        ESP_LOGI("play", "clip=%d frame=%d dec=%lldms", s_rid, s_frame, (esp_timer_get_time() - d0) / 1000);
    s_frame++;
    return true;
}
