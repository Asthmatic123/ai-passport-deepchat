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
// UI 终版 2026-11-24:底图改为运行时生成、图标换 12 枚小蒙版(省 38.4KB 底图 + 12KB 图标)
#include "pb_ui_icons.h"

extern const unsigned char playback_frames_start[] asm("_binary_playback_frames_bin_start");
extern const unsigned char playback_frames_end[]   asm("_binary_playback_frames_bin_end");
extern const unsigned char idle240_start[] asm("_binary_idle240_bin_start");   // 待机 240 档(天机打包)
extern const unsigned char idle240_end[]   asm("_binary_idle240_bin_end");

#include "tjpgd/tjpgd.h"   // vendored 自 LVGL(ChaN tjpgd R0.03,许可头保留)
#include "lvgl.h"         // 仅为取 16px CJK 字模渲染 UI 文字层(开发者 2026-11-20 分层令)

#define PB_W 240                       // 屏 240
#define SRC_W 120                      // 8 片源帧 120x120(横纵各 2x 全行上屏)
#define PB_FPS 20        // 开发者新设计:目标 20fps,能更高则放开
#define PB_POOL 4096                      // lv_tjpgd 同款工作区规格
#define PB_SAVER_N 11                     // 屏保十一片(容器 0..10;2026-12-11:v2 片仓 clip0 换显形片,原十片顺移)
#define PB_IDLE_MS 120000                 // 无操作 120s 回屏保
#define PB_DIM_MS 20000                   // 开发者 2026-11-25 令:待机闲 20s 降背光省电
#define PB_DIM_PCT 25                     // 降后亮度百分比(LED 微亮仍可见)

static uint8_t s_pool[PB_POOL];           // tjpgd 表+MCU 工作区
static int s_frame = -1;                 // -1 = 尚未起播,下一 tick 从 0 起
static int64_t s_next_us;
static esp_lcd_panel_handle_t s_panel;

typedef struct { const uint8_t *p, *end; } pb_src_t;

static size_t pb_infunc(JDEC *jd, uint8_t *buf, size_t nbyte) {
    pb_src_t *s = jd->device;
    size_t n = (size_t)(s->end - s->p);
    if (n > nbyte) n = nbyte;
    if (buf) memcpy(buf, s->p, n);
    s->p += n;
    return n;
}

// —— 开发者新设计 2026-11-22 二:8 片首尾相连轮播(旧待机片不显) ——
// 源帧 120x120 q8,横纵各 2x 全行上屏(屏 y0..239);下部 y240..319 桌面静态图。20fps。
// 16 源行=32 屏行 条带(15.36KB)。双缓冲交替:填 B 期间 A 在传,draw(B) 开头 IDF 自动 drain A,
// 消除「同一缓冲被下一次事务抢读」——此双缓冲防抢读,与旧立绘帧双缓冲(治撕裂)不同事。
static uint16_t s_stripbuf[2][32 * PB_W];
static int s_bb;

static bool s_desk_done;                         // 下部桌面图已贴
static volatile bool s_bub_force;                 // 出字方要求强贴一次(不靠一次性 dirty)
void demo_playback_bubble_refresh(void) { s_bub_force = true; }

// ── 台词卡分页(开发者 2026-11-24 令:假流式,翻到末页停住) ──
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
// item96 省电黑屏:屏保再无操作 5 分钟 → 背光 0 + 停重绘;任意键亮屏回主界面(吞这一下)
#define PB_OFF_MS 300000
static volatile bool s_scr_off;
static int64_t s_saver_t0;                       // 进屏保时刻(黑屏 5 分钟起点)
static int64_t s_breath_t0;                      // 黑屏呼吸起点(item99)
static int64_t s_breath_us;                      // 上次调背光时刻(节流 100ms)
static void pb_blank_panel(void);                // 前向:进黑屏先整屏填黑
static bool pb_idle_base(void);                  // 前向:黑屏唤醒同步重绘
static void pb_desk_blit(void);
static void pb_screen_on(const char *why);       // 前向:pause/touch 在定义前用
static bool s_base_again;                        // 进待机後第二 tick 再贴一次底图(键致 LVGL flush 会吞掉首贴)
static int s_wr_min;                             // 条带写出下限屏行:0=全写;240=状态卡重贴专用(只覆写 y240 以下)
static int64_t s_act_us;                         // 末次按键活动时刻
static int64_t s_swallow_us;                     // 唤醒后吞键窗口(只针对唤醒那一次按键)
static int     s_wake_btn = -1;                  // 触发唤醒的键;-1=无待吞
static bool s_hold;                              // 真=暂停 120s 计时(对话/文字页中)
static volatile bool s_playback_paused;          // 七轮:TTS/对话期真正停播片(不解码/不读flash/不刷屏)
void demo_playback_pause(bool on) {
    s_playback_paused = on;
    if (s_scr_off) { s_act_us = esp_timer_get_time(); pb_screen_on("audio"); }   // item96:放音/播报开始必亮屏
}
static volatile bool s_page;                     // 真=全屏文字页在身:立绘歇笔(开发者 2026-11-23 裁①)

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
// —— UI 终版(2026-11-24 落地;依据 Docs/ui-design-1123/UI新版设计说明-Agent落地施工规范-2026-11-23.md)——
// 分层:立绘区 y0..239 由 JPEG 直写,顶栏 5 枚图标在解码回调里合成;
//       状态卡区 y240..319 全部运行时生成(省 38.4KB 底图),台词卡与右列图标同层合成。
#define UI_CARD_X   3
#define UI_CARD_Y   246
#define UI_CARD_W   207
#define UI_CARD_H   72
#define UI_TX       24          // v10:文字左侧让位避框线(开发者 2026-12-11);只代表左侧,右侧只让 8px
#define UI_TW       197
#define UI_LINES    3
#define UI_CELL     17
#define UI_H1       16
#define UI_LH_T     210         // 行距 21px:不换字号,用底部余量换首行硬净空
#define UI_H1_T     160         // 单行墨迹高 16.0px
#define UI_BASE_ASC   13          // 17px 字模压行后的共用基线(沿用 2026-11-25 实机观感)
// 赛博化终版色值(RGB565 原生值,cyber-firmware/SPEC.md);写入行缓冲(小端)前统一 sw()
#define C_BACKING     0x0042   // 状态卡底色:暗墨青 #020810(与 JPEG 框顶 backing 同系)
#define C_ICE         0x3F9E   // 冰青 #37F3FA:焦点/高亮/用户发言/识别(规范 §1/§3)
#define C_TXT_USER    C_ICE    // 用户发言冰青
#define C_TXT_AGENT   0xEF3B   // Agent 白 #EEF2F6
#define C_ICON_IDLE   0xEF9E   // 图标白 #EEF2F6(chevron/gear)
#define C_ICON_BAT    0xEF9E   // 顶栏图标全白(规范 §2)
#define C_ICON_VOL    0xEF9E   // 顶栏图标全白
#define C_ICON_SPK    0xEF9E   // 顶栏图标全白
#define C_ST_REC      0xFB8E   // 录音珊瑚红(保留)
#define C_ST_ASR      C_ICE    // 识别冰青
#define C_ST_THINK    0xFE62   // 思考琥珀(保留)
#define C_ST_ANSWER   0x6F36   // 回答薄荷绿(保留)
#define C_HILITE      C_ICE    // 焦点冰青(替代暖金黄铜)
#define C_ICON_NEWS_OFF 0x8CB3 // 新闻手动关:灰 #8C949C(气泡灰态)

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

// 顶栏(立绘区):电池 24x12 @6,5;− 14 @176,6;喇叭 14 @197,6;+ 14 @218,6
static void pb_top_row(int y, uint16_t *row) {
    int sel = demo_stream_icon_sel();
    bool pr = demo_stream_icon_pressed();
    pb_blit_icon(y, row, &PB_UI_BATTERY, 11, 8, C_ICON_BAT);
    {   // 电池按电量填充(开发者 2026-11-29);读数缓存 1s:I2C 每行读会拖垮播片
        static int s_soc_cached = -1;
        static int64_t s_soc_next_us;
        if (esp_timer_get_time() >= s_soc_next_us) {
            extern int bsp_battery_soc(void);
            s_soc_cached = bsp_battery_soc();
            s_soc_next_us = esp_timer_get_time() + 60000000;   // 60s 读一次(开发者口径)
        }
        int soc = s_soc_cached;
        if (soc >= 85) soc = 100;                     // 85% 以上按满格画
        if (soc > 0) {
            int ly2 = y - 8;                          // v6.1 扁电池 26x21 画在 (11,8):图标内行
            if (ly2 >= 8 && ly2 <= 12) {              // 扁版内腔实心行 y8..12(y7/y13 为 AA 边,不灌)
                int fill = (14 * soc) / 100;          // 内腔宽 14px(蒙版 x5..18),不盖外框(x0..4)与极耳(x20..25)
                for (int i = 0; i < fill; i++) {
                    int px = 11 + 5 + i;
                    if (px < PB_W) row[px] = sw(C_ICON_BAT);
                }
            }
        }
    }
    pb_blit_icon(y, row, &PB_UI_SPEAKER, 194, 10, C_ICON_SPK);
    pb_blit_icon(y, row, &PB_UI_VOLM, 173, 10, (sel == UI_FOC_VOLM) ? (pr ? C_ST_REC : C_HILITE) : C_ICON_VOL);
    pb_blit_icon(y, row, &PB_UI_VOLP, 210, 10, (sel == UI_FOC_VOLP) ? (pr ? C_ST_REC : C_HILITE) : C_ICON_VOL);
    // item99:报纸 icon 恢复=「定时搭话」开关(与配网页同 NVS;开亮关暗,右下勾/X)
    {   // 2026-12-02 开发者终定:第六轮转项=右上 x213,y26 音量簇下的报纸(不分上下栏)。
        // 选中(sel==UI_FOC_NEWS)加暖金焦点框,OK 单击切 NVS;本体右下勾/X 随开关态;底部不再重复画。
        bool nw = demo_stream_news_on();
        pb_blit_icon(y, row, nw ? &PB_UI_NEWS : &PB_UI_NEWS_OFF, 211, 32,
                     (sel == UI_FOC_NEWS) ? (pr ? C_ST_REC : C_HILITE)
                                          : (nw ? C_TXT_AGENT : C_ICON_NEWS_OFF));
    }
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

// 赛博化:文字直落 backing,排版位置照定稿(x3 起、y246 起,行矩不变)。
// 动态垂直量算保留:多行内容依真实墨迹在 246..317 区块内定首行,单行/少行自然上靠。
static int pb_card_text_top(const pb_line_t *ln, int n) {
    const int pitch = UI_LH_T / 10;
    int minv = 999, maxv = -999;
    for (int i = 0; i < n; i++) {
        int base = i * pitch;
        if (base + ln[i].vtop < minv) minv = base + ln[i].vtop;
        if (base + ln[i].vbottom > maxv) maxv = base + ln[i].vbottom;
    }
    int content_h = maxv - minv + 1;
    int avail_h = 317 - UI_CARD_Y + 1;               // 246..317 全部可用(无卡框)
    int visual_top = (avail_h - content_h) / 2 + 2 - 16;   // v4:照烘烤版排版,首行墨迹上靠 y247(原居中偏下 16)
    if (visual_top < 0) visual_top = 0;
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
    int n = pb_layout(txt + s_card_off, UI_CARD_W - UI_TX - 8,   // 右让 8px:右端最远 x202,展开图标 x209 外留 7px
                      s_card_view.lines, UI_LINES, &s_card_adv);
    s_card_more = (txt[s_card_off + s_card_adv] != 0);
    s_card_view.n = n;
    s_card_view.color = tcol;
    s_card_view.top = pb_card_text_top(s_card_view.lines, n);
    s_card_view.x = (n > 1) ? UI_CARD_X + UI_TX            // v10:多行左对齐起点右移一格,与折行内收一致避右列图标
                            : UI_CARD_X + (UI_CARD_W - s_card_view.lines[0].w) / 2;
    s_card_view.center_each = (demo_stream_ui_state() == 0);   // 待机引导逐行居中;答话多行仍左对齐便读
    s_card_view.valid = true;
}

// 状态卡区(y240..319)赛博化:墨青 backing + dlg11 对话框边框线延续(定稿 cyber-firmware/mockup-on.png)。
// 边框几何照定稿:顶角装饰 y240-243 接 JPEG 内烘焙的切角;主竖线 x6/x233 y244-309;
// 外细线 x3/x236 y244-313;底边 y311-312 x20-219,两端 45° 斜切(x9/x230,y310)。
// 状态卡区合成层(v3):backing/边框/角饰已烘焙进 240x320 底图 JPEG,此处只叠动态元素——
// 文字、右列展开/齿轮图标、焦点框。绝不填底色:解码行里已含烘焙 backing。
static void pb_bottom_row(int y, uint16_t *row) {
    int ly = y - 240;
    if (ly < 0 || ly >= 80) return;
    if (s_card_view.valid) {
        pb_text_row(y, row, s_card_view.lines, s_card_view.n,
                    s_card_view.x, s_card_view.top, s_card_view.center_each, s_card_view.color);
    }
    int sel = demo_stream_icon_sel();
    bool pr = demo_stream_icon_pressed();
    pb_blit_icon(y, row, &PB_UI_CHEV, 209, 231, (sel == UI_FOC_CHEV) ? (pr ? C_ST_REC : C_HILITE) : C_ICON_IDLE);
    pb_blit_icon(y, row, &PB_UI_GEAR, 211, 288, (sel == UI_FOC_GEAR) ? (pr ? C_ST_REC : C_HILITE) : C_ICON_IDLE);
}

// item120:音量浮层——VOLM/VOLP 后主屏中央大数字约 2s。走底图行合成(同 pb_outfunc 管线),
// 到期/连按均由 tick 置 pending 重贴恢复;屏保/黑屏期不合成(底图只在待机重贴)。
static int64_t s_vol_ov_until;   // 截止时刻(us),0=无
static int     s_vol_ov_val = -1;// 待合成音量,-1=不画
static bool    s_vol_ov_pending; // 待 tick 重贴(触发或恢复)

// 5x7 数码 0-9 + '%',bit4=最左像素
static const uint8_t S_VOL_F[11][7] = {
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},   // 0
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},   // 1
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},   // 2
    {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},   // 3
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},   // 4
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},   // 5
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},   // 6
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},   // 7
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},   // 8
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},   // 9
    {0x19,0x1A,0x02,0x04,0x08,0x0B,0x13},   // %
};
#define VOL_SC   7
#define VOL_GW   (5 * VOL_SC)              // 单字 35px
#define VOL_GH   (7 * VOL_SC)              // 49px
#define VOL_BOX_X0 28                      // 底条 x
#define VOL_BOX_X1 212
#define VOL_BOX_Y0 146
#define VOL_BOX_Y1 215
#define VOL_DIG_Y  160                     // 数字顶(盒内居中)

// 底图行合成:box 行填卡底色;数字行再叠字形。row 已是面板字节序(pb565 输出)。
static void pb_vol_row(int y, uint16_t *row) {
    if (y < VOL_BOX_Y0 || y >= VOL_BOX_Y1) return;
    uint16_t box = sw(C_BACKING), ink = sw(C_HILITE);
    for (int x = VOL_BOX_X0; x < VOL_BOX_X1; x++) row[x] = box;
    int gy = y - VOL_DIG_Y;
    if (gy < 0 || gy >= VOL_GH) return;
    char tmp[8]; int n = 0, v = s_vol_ov_val;
    if (v >= 100) { tmp[n++] = '1'; tmp[n++] = '0'; tmp[n++] = '0'; }
    else if (v >= 10) { tmp[n++] = (char)('0' + v / 10); tmp[n++] = (char)('0' + v % 10); }
    else tmp[n++] = (char)('0' + v);
    tmp[n++] = '%';
    int total = n * VOL_GW + (n - 1) * VOL_SC;
    int x0 = (PB_W - total) / 2;
    int sy = gy / VOL_SC;
    for (int k = 0; k < n; k++) {
        int gid = (tmp[k] == '%') ? 10 : tmp[k] - '0';
        const uint8_t bits = S_VOL_F[gid][sy];
        int gx0 = x0 + k * (VOL_GW + VOL_SC);
        for (int sx = 0; sx < 5; sx++) {
            if (!((bits >> (4 - sx)) & 1)) continue;
            int px0 = gx0 + sx * VOL_SC;
            for (int dx = 0; dx < VOL_SC; dx++) row[px0 + dx] = ink;
        }
    }
}

void demo_playback_vol_overlay(int pct) {       // demo.h:item120 音量浮层入口
    s_vol_ov_val = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    s_vol_ov_until = esp_timer_get_time() + 2000000;   // 2s
    s_vol_ov_pending = true;                            // tick 重贴合成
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
        if (s_dup == 1) {
            uint16_t *line = r0 - (size_t)rect->left;
            pb_top_row(s_ty0 + y, line);                   // 顶栏合成:r0 已偏移到本 MCU 块左缘
            if (s_ty0 == 0) pb_bottom_row(s_ty0 + y, line); // v3 整屏底图:状态卡区文字/图标同行合成(行内已是烘焙 backing)
        }
        if (rect->right == (int)jd->width - 1) {          // 本源行满:每 16 源行整块写一次
            int last = (y == (int)jd->height - 1);
            if ((y - s_srow0) == 15 || last) {
                int rows = s_dup * (y - s_srow0 + 1);
                // item120:音量浮层——仅待机底图(dup=1,ty0=0)在块写出前合成数字
                if (s_vol_ov_val >= 0 && s_dup == 1 && s_ty0 == 0)
                    for (int yy = s_srow0; yy <= y; yy++)
                        pb_vol_row(yy, s_stripbuf[s_bb] + (size_t)(yy - s_srow0) * PB_W);

                if (s_ty0 + s_dup * s_srow0 >= s_wr_min)   // v3:状态卡重贴只写 y>=240 块,上屏烘焙区不重发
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

// 背光淡变(开发者准方案①):4 步 ×30ms ≈ 120ms,只动 LEDC,不碰屏数据
static void pb_bl_fade(int from, int to) {
    int step = (to > from) ? 25 : -25;
    for (int p = from; p != to; p += step) {
        bsp_display_backlight((uint8_t)p);
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    bsp_display_backlight((uint8_t)to);
}

// 模式内片序:屏保洗牌循环——0 号段恒打头,1..9 每轮 Fisher-Yates 重洗(开发者 11-27 令:每次回屏保不同序);待机恒末片
static uint8_t s_perm[PB_SAVER_N] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };  // 播放排列:s_perm[槽位]=片号
static void pb_shuffle(void) {
    s_perm[0] = 0;
    for (int i = 1; i < PB_SAVER_N; i++) s_perm[i] = (uint8_t)i;
    for (int i = PB_SAVER_N - 1; i > 1; i--) {
        int j = 1 + (int)(esp_random() % (uint32_t)i);
        uint8_t t = s_perm[i]; s_perm[i] = s_perm[j]; s_perm[j] = t;
    }
}
// 2026-12-11:开机显形片。重启后 clip0(materialize)播完一轮即转待机,不入屏保循环;
// 用一次性标志区分「开机首播」与「屏保循环里的 clip0 打头重播」(后者行为不变)。
static bool s_boot_once = true;
static int pb_next_clip(int r) {
    int slot = 0;
    for (int i = 0; i < PB_SAVER_N; i++) if (s_perm[i] == r) { slot = i; break; }
    if (++slot >= PB_SAVER_N) { pb_shuffle(); slot = 0; }   // 走完一轮:重洗回首(0 仍打头)
    return s_perm[slot];
}
static void pb_goto_clip(int r) { s_rid = (uint8_t)r; s_frame = 0; s_ropen = 0; }

// 设计决定:任意键唤醒待机动态并重置 120s 计时
int demo_playback_mode(void) { return s_mode; }   // 0=屏保 1=待机
// item98:后台抓取(知乎)只许在屏保/黑屏空闲时——对话/放音/全屏页/页面操作期间不抓
bool demo_playback_can_prefetch(void) {
    return (!s_mode || s_scr_off) && !s_hold && !s_page && !s_playback_paused;
}
void demo_playback_touch(void) {
    s_act_us = esp_timer_get_time();
    pb_screen_on("touch");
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

// item96 黑屏亮屏统一入口。item102:先同步重绘再开背光——原来只置 pending 让 tick 画,
// 定时搭话时 ds 轮次/锁竞争会让 tick 来不及画,屏保持全黑。
static void pb_screen_on(const char *why) {
    if (!s_scr_off) {
        if (s_dimmed) {              // item123:待机仅降亮(非黑屏)时定时搭话也要回亮
            s_dimmed = false;
            bsp_display_backlight(100);
            ESP_LOGI("play", "screen wake(%s) -> undim", why);
        }
        return;
    }
    extern volatile bool g_lcd_flush_skip;
    s_scr_off = false;
    s_dimmed = false;
    s_mode = 1;                      // 回主界面(待机),别回屏保
    s_pending_mode = -1;
    s_pending_faded = false;
    s_frame = 0; s_fade_in = false;
    s_base_again = true; s_desk_done = false;
    g_lcd_flush_skip = false;
    bool drew = false;
    if (pb_lock(200)) {              // 先画后亮,避免黑屏闪
        pb_idle_base();
        pb_desk_blit();
        s_desk_done = true;
        bsp_lvgl_unlock();
        drew = true;
    }
    // item117:黑屏期面板 display-off(0x28)停扫描,GRAM 重绘已落,最后一步才 0x29 开显+点背光
    if (s_panel) esp_lcd_panel_disp_on_off(s_panel, true);
    bsp_display_backlight(100);
    ESP_LOGI("play", "screen wake(%s) -> redraw=%d", why, (int)drew);
}

bool demo_playback_wake(int btn) {               // 返回真:本次按键仅作唤醒,页面勿再执行功能
    s_act_us = esp_timer_get_time();
    pb_screen_on("key");
    if (!s_mode && s_pending_mode < 0) {         // 屏保→待机:tick 内淡出再切
        s_pending_mode = 1; s_pending_faded = false; s_pending_retry = 0;
        s_wake_btn = btn;
        s_swallow_us = s_act_us + 350000;        // 350ms 兜底:CLICK 由按键任务迟合成
        return true;
    }
    return false;                                // 黑屏但已在待机:仅亮屏,不吞键
}

// 定时新闻播报(2026-12-02):非按键来源强制亮屏——屏保中置切态,下个 tick 淡出切待机,
// 并刷新 s_act_us 防 120s 无操作又立刻回屏保。须在 stream_task 上下文调(同 tick)。
void demo_playback_wake_remote(void) {
    s_act_us = esp_timer_get_time();
    pb_screen_on("remote");                      // item96:定时播报/搭话到点也亮屏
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

static bool pb_idle_base(void) {                     // 进待机态贴底图一次(1:1, v3 整屏 y0..319,含烘焙状态卡)
    if (!pb_idle_locate()) return false;
    pb_card_prepare();                                  // 文字/图标随底图行内合成(v3)
    pb_src_t src = { idle240_start + s_bi_o, idle240_start + s_bi_o + s_bi_s };
    JDEC jd;
    s_dup = 1; s_ty0 = 0; s_srow0 = 0; s_wr_min = 0;
    bool ok = jd_prepare(&jd, pb_infunc, s_pool, sizeof(s_pool), &src) == JDR_OK &&
              jd.width == 240 && jd.height == 320 && jd_decomp(&jd, pb_outfunc, 0) == JDR_OK;
    if (!ok) ESP_LOGW("play", "idle base fail");
    return ok;
}

// 屏保底部(开发者清单第 4 条)。屏保帧 120x120 放大两倍只铺 y0..239,状态卡区 y240..319
// 从没人画过——若只画文字那一条,切换后上下的待机木纹会残留成「半截」。故整块 80 行刷黑再落字。
static void pb_saver_hint(void) {
    const int TY0 = 240, TH = 80;                     // 整块状态卡区
    const int TY  = 271;                              // 240-319 区正中(80-18)/2;原 300 贴底(2026-11-25)
    for (int r = 0; r < TH; r += 32) {                // 32+32+16 三次,与 pb_desk_blit 同节奏
        int rows = (TH - r) < 32 ? (TH - r) : 32;
        uint16_t *buf = s_stripbuf[s_bb];
        for (int i = 0; i < rows; i++) {
            uint16_t *row = buf + (size_t)i * PB_W;
            for (int x = 0; x < PB_W; x++) row[x] = sw(C_BACKING);   // 墨青 backing,与待机同底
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

static void pb_desk_blit(void) {                       // 状态卡区重贴(v3):backing/边框已烘焙——重解码整幅底图,
    if (!pb_idle_locate()) return;                     // 行内合成新文字/图标,只写出 y>=240 的条带(上屏 240 行不重发)
    pb_card_prepare();
    pb_src_t src = { idle240_start + s_bi_o, idle240_start + s_bi_o + s_bi_s };
    JDEC jd;
    s_dup = 1; s_ty0 = 0; s_srow0 = 0; s_wr_min = 240;
    jd_prepare(&jd, pb_infunc, s_pool, sizeof(s_pool), &src);
    jd_decomp(&jd, pb_outfunc, 0);
    s_wr_min = 0;
}

static void pb_repaint_static(void) {                    // 选中/状态变:重贴 240 底图与桌面(含 icon)
    if (!s_panel) return;
    if (!pb_lock(200)) return;
    pb_idle_base();
    pb_desk_blit();
    bsp_lvgl_unlock();
}

// 只有卡上文字/秒数变(签名高位未动):只重贴状态卡 80 行,不碰 240×240 底图。
// 开发者 2026-11-25:读秒只该改数字,整图每秒重刷白占算力、和声音抢核。
static void pb_repaint_card(void) {
    if (!s_panel) return;
    if (!pb_lock(200)) return;
    pb_desk_blit();
    bsp_lvgl_unlock();
}

void demo_playback_restore(void) { pb_repaint_static(); }   // 退页即时整屏重贴(免残页)

// item100:整屏填黑(320 行×10 条带,32 行/带)。黑屏期间 LVGL flush 已停,单写者安全。
static void pb_blank_panel(void) {
    if (!s_panel) return;
    uint16_t *buf = s_stripbuf[s_bb ^ 1];   // 用不在途的缓冲,防覆盖刚下发的条带
    memset(buf, 0, sizeof(uint16_t) * PB_W * 32);
    for (int y = 0; y < 320; y += 32) {
        int rows = (320 - y) < 32 ? (320 - y) : 32;
        esp_lcd_panel_draw_bitmap(s_panel, 0, y, 240, y + rows, buf);
    }
}

bool demo_playback_tick(void) {
    int64_t now = esp_timer_get_time();
    if (s_frame < 0) { s_frame = 0; s_next_us = now; }
    if (!s_panel) s_panel = bsp_display_panel();
    if (!s_panel) return false;
    if (s_page) return false;                    // ownership 只在 demo_playback_page() 同锁切换
    // item120:音量浮层——到期恢复(先清值再 pending,重贴即无数字底图);触发/恢复都走重贴
    if (s_vol_ov_val >= 0 && s_vol_ov_until && now >= s_vol_ov_until) {
        s_vol_ov_val = -1; s_vol_ov_until = 0; s_vol_ov_pending = true;
    }
    if (s_vol_ov_pending && s_mode && !s_scr_off) {
        s_vol_ov_pending = false;
        pb_repaint_static();
    }
    if (s_scr_off) {                             // item96:黑屏期不画不动画;亮屏走按键/播报/放音路径
        // item100:呼吸微光——1.5%↔3.5%(10bit duty 15..36),6s 三角波,25ms 步进,只调 PWM
        if (now - s_breath_us > 25000) {
            s_breath_us = now;
            int pos = (int)((now - s_breath_t0) / 25000) % 240;   // 0..239 → 25ms 步(6s)
            int tri = pos < 120 ? pos : 240 - pos;                // 0..120 三角
            bsp_display_backlight_raw((uint16_t)(15 + tri * 21 / 120));   // 15..36
        }
        return false;
    }
    if (s_mode && !s_desk_done && pb_lock(50)) {    // 状态卡区只在待机档;屏保由 pb_saver_hint 负责底部
        pb_desk_blit();
        s_desk_done = true;
        bsp_lvgl_unlock();
    }
    // 出字:重贴状态卡区(台词卡)。s_bub_force 由出字方置,防一次性 dirty 在拿不到锁时丢失。
    if (s_desk_done && s_bub_force && pb_lock(50)) {
        s_bub_force = false;
        pb_desk_blit();
        bsp_lvgl_unlock();
    }
    if (s_pending_mode >= 0) {                             // 切态:先淡出→换档→首帧後淡入
        // 从当前亮度淡出:屏保降亮期被新闻唤醒不先跳满 100 再灭(闪烁元凶之一)
        if (!s_pending_faded) { pb_bl_fade(s_dimmed ? PB_DIM_PCT : 100, 0); s_pending_faded = true; }
        bool done = false;
        if (s_pending_mode) {                               // 进待机:底图 1:1 贴满,再逐帧写动带
            if (pb_lock(200)) { s_mode = 1; pb_idle_base(); bsp_lvgl_unlock(); done = true; }
        } else { s_mode = 0; pb_shuffle(); pb_goto_clip(0); done = true; }
        if (done) { s_boot_once = false;                      // 无论自然播完还是按键跳过:到过一次待机,开机显形即告结束
                    s_pending_mode = -1; s_pending_faded = false; s_pending_retry = 0; s_frame = 0; s_fade_in = true; s_base_again = s_mode;
                    s_saver_t0 = s_mode ? 0 : now;   // item96:进屏保记时,回待机清零
                    s_desk_done = false; }   // 底部文案随模式变(屏保「任意键激活」),须重贴一次
        else if (++s_pending_retry > 25) {           // 500ms 内始终拿不到锁:放弃本次切态,抬亮防黑屏
            ESP_LOGW("play", "mode switch lock busy>25, abort fade-in");
            s_pending_mode = -1; s_pending_faded = false; s_pending_retry = 0;
            bsp_display_backlight(100);
            return false;
        } else { return false; }                     // 锁被占:保持黑场下轮再切;抬亮会与下拍淡出形成闪烁
    }
    if (s_mode && !s_hold && s_pending_mode < 0 && now - s_act_us > (int64_t)PB_IDLE_MS * 1000) { // 闲 120s:回屏保
        demo_stream_msg_clear();          // 开发者 2026-11-24 令:进屏保即清台词卡,全屏文字页与历史不动
        s_pending_mode = 0; s_pending_faded = false; s_pending_retry = 0;
    }
    // 待机闲 20s 降背光省电(开发者 2026-11-25 令);屏保首帧 fade-in 毕即降。
    // s_hold(对话/文字页)期间不降:对话中屏是人盯着看的。
    if (!s_dimmed && !s_hold && s_pending_mode < 0) {
        if ((s_mode && now - s_act_us > (int64_t)PB_DIM_MS * 1000) || (!s_mode && !s_fade_in)) {
            s_dimmed = true;
            bsp_display_backlight(PB_DIM_PCT);
        }
    }
    // item96:屏保再无操作 5 分钟→黑屏(背光 0+停 LVGL/动画);按键/播报/放音/页面操作唤醒。
    // item99:开机即屏保时 done 块不跑,s_saver_t0 可能为 0——这里补起点,否则呼吸永不触发。
    if (!s_mode && s_pending_mode < 0 && !s_saver_t0) s_saver_t0 = now;
    if (!s_mode && !s_hold && !s_playback_paused && s_pending_mode < 0 && !s_scr_off && s_saver_t0) {
        if (now - s_saver_t0 > (int64_t)PB_OFF_MS * 1000) {
            if (!prov_active()) {   // 配网中不黑
                extern volatile bool g_lcd_flush_skip;
                s_scr_off = true;
                g_lcd_flush_skip = true;
                pb_blank_panel();                             // item100:先整屏填黑,低背光下不再看到定格画面
                // item117:CPU 填黑不在被扫描层——改发硬件 display-off(0x28)停扫描输出,
                // GRAM 内容不再上屏,是真黑;唤醒在 pb_screen_on 重绘后补 0x29。
                esp_err_t de = s_panel ? esp_lcd_panel_disp_on_off(s_panel, false) : ESP_ERR_INVALID_STATE;
                s_breath_t0 = now;
                s_breath_us = 0;
                bsp_display_backlight_raw(15);
                ESP_LOGI("play", "screen blank (disp_off=%s) -> breathing start", esp_err_to_name(de));
            } else s_saver_t0 = now;                          // 忙场景顺延,回来再算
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
            ESP_LOGD("play", "idle frame=%d dec=%lldms", s_frame, (esp_timer_get_time() - bd0) / 1000);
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
        if (s_boot_once && s_rid == 0 && s_pending_mode < 0) {   // 开机显形片播完:走淡出切态进待机,跳过键已被 wake 自然覆盖
            s_boot_once = false;
            s_pending_mode = 1; s_pending_faded = false; s_pending_retry = 0;
            s_frame = 0;
            return false;
        }
        s_boot_once = false;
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
    if (s_mode == 0 && !s_desk_done) {                    // 开发者清单第 4 条:屏保首次画底部提示
        if (pb_lock(50)) { pb_saver_hint(); s_desk_done = true; bsp_lvgl_unlock(); }
    }
    if ((s_frame % 20) == 0)
        ESP_LOGD("play", "clip=%d frame=%d dec=%lldms", s_rid, s_frame, (esp_timer_get_time() - d0) / 1000);
    s_frame++;
    return true;
}
