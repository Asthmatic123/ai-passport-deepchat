// main/demo_stream.c —— 推帧实测: WiFi TCP(主)/USB-CDC 收64色索引帧 → 查表展开RGB565 → SPI。
// 协议: [0xA5 0x5A][w:u16le][h:u16le] + w*h B 索引(1B/px, 共享64色表)。
// 色表由 PC 端生成后同协议下发一次(特殊帧: w=0,h=64,数据=64*3B RGB888)。
// WiFi: STA 连 CONFIG_DEMO_WIFI_SSID/PASSWORD, TCP 服务 :8080, 连上后收帧。
// USB-CDC 路保留作 fallback(无凭据或 WiFi 失败时用)。
#include "demo.h"
#include "demo_radio.h"
#include "bsp_display.h"
#include "bsp_audio.h"
#include "bsp_battery.h"
#include "deepseek.h"
#include "qwen_rt.h"
#include "xz_voice.h"

// v1.9-new:小智语音派发——linkmode==3 走 xz_voice(xiaozhi 云),余走 qwen_stub(恒 false)。
static inline bool v_xz(void) { extern int prov_linkmode(void); return prov_linkmode() == 3; }
static inline bool voice_ready(void) { return v_xz() ? xz_ready() : qw_ready(); }
static inline bool voice_busy(void)  { return v_xz() ? xz_busy()  : qw_busy(); }
static inline qw_state_t voice_state(void) { return v_xz() ? xz_state() : qw_state(); }
static inline int voice_ui(void)     { return v_xz() ? xz_ui_state() : qw_ui_state(); }
static inline bool voice_holding(void)  { return v_xz() ? xz_holding()  : qw_holding(); }
static inline bool voice_waiting(void)  { return v_xz() ? xz_waiting_for_mic() : qw_waiting_for_mic(); }
static inline bool voice_ptt_busy(void) { return v_xz() ? xz_ptt_busy() : qw_ptt_busy(); }
static inline void voice_hold(bool on)  { if (v_xz()) xz_hold(on); else qw_hold(on); }
#include "ui_pixel.h"
#include "esp_lcd_panel_ops.h"
#include "driver/usb_serial_jtag.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <fcntl.h>
#include "lwip/netdb.h"
#include "lvgl.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include <string.h>
#include <errno.h>

#define FW 240
#define FH 240
#define MERGE_GAP 0
static void donor_hold(void);            // 前向:上云让渡池
extern volatile bool g_lcd_flush_skip;   // bsp_display.c:播片占屏时抑制 LVGL flush

static lv_obj_t *s_scr;
static TaskHandle_t s_task;
static volatile bool s_run;
static volatile bool s_wifi_ok;
static volatile bool s_wifi_ever;              // 曾连上过:开机联网宽限只给「从未连上」的前 30s(v1.1.4)
static int  s_provisioned = -1;                // item95:-1未判 0未配网 1已配网(懒判,重启前 NVS 不变)
static esp_netif_t *s_netif;
static esp_event_handler_instance_t s_ev_wifi, s_ev_ip;
// 底部 UI 控件
static lv_obj_t *s_lab_text, *s_lab_sub, *s_lab_talk, *s_lab_vol, *s_lab_bat;
static lv_obj_t *s_btn_talk, *s_btn_vol, *s_dot;
static int s_focus;                       // 0=对话 1=音量 2=文本框(全页浏览) 电量不可选
static bool s_page_on;                    // 全页浏览在身(定义在后,先声明供 exit 用)
static void ds_page_exit(void);           // 前向:退页/换焦点时收浏览态
static int s_volume = 100;                // 音量百分比(2026-12-09 开发者案:默认 100 只降不升,NVS "vol" 持久)
// 音量防抖写:NVS 每次按键都写会磨 flash;3s 内连按合并为一写。
static esp_timer_handle_t s_vol_save_tmr;
static void vol_save_cb(void *arg) {
    (void)arg;
    char b[8]; snprintf(b, sizeof b, "%d", s_volume);
    extern void prov_set_str(const char *key, const char *val);
    prov_set_str("vol", b);
    ESP_LOGI("stream", "volume saved nvs=%d", s_volume);
}
static void vol_save_defer(void) {
    if (!s_vol_save_tmr) {
        const esp_timer_create_args_t a = {.callback = vol_save_cb, .name = "volsave"};
        if (esp_timer_create(&a, &s_vol_save_tmr) != ESP_OK) return;
    }
    esp_timer_stop(s_vol_save_tmr);
    esp_timer_start_once(s_vol_save_tmr, 3000000);
}
// 开机恢复:NVS 有值用之(钳 0~100),无则保持默认 100
static void vol_load(void) {
    static bool done;
    if (done) return;
    done = true;
    char b[8];
    extern int prov_get(const char *key, char *buf, size_t cap);
    if (prov_get("vol", b, sizeof b) > 0) {
        int v = atoi(b);
        if (v >= 0 && v <= 100) { s_volume = v; bsp_audio_volume_prime(); }
    }
}
// 2026-11-24 新版 5 焦点一阶循环:①音量− ②音量+ ③台词卡/Mic ④展开 ⑤齿轮;默认 ③
// UI_FOC_* 定义已移 demo.h(r31:demo_playback.c 画焦点框也用,两处共用防裸数字漂移)
static int  s_icon_sel = UI_FOC_CARD;
static volatile bool s_icon_pressed;      // OK 按下态(仅绘制用)
static volatile bool s_mic_held;          // mic 物理按住期(2026-11-23 设计决定:仅此段锁键)
static volatile bool s_news_on;           // 新闻播报态缓存:stream_task 每拍刷新,NVS 不直读绘制路径
static volatile bool s_selftest_busy;       // 开机 ds_selftest 同步 TLS 窗口:配网页据此避让堆峰
bool demo_stream_selftest_busy(void) { return s_selftest_busy; }
// v1.4 长按 UP/DOWN 连翻:0=无 1=UP(上一页) 2=DOWN(下一页);stream_task 每 20ms 拍检查,
// LONG 认定后约 800ms 首翻,之后 1.5s/页,松手(RELEASE)即停。短按 CLICK 仍走 icon_rot 轮转不变。
static volatile int  s_page_hold;         // 0/1/2
static volatile int64_t s_page_next_us;   // 下一次手动翻页时刻(us),0=未排程
static volatile bool s_page_manual;       // 本条消息已被长按手动接管,松手后不再自动翻
#define PAGE_HOLD_FIRST_US    800000LL     // LONG 认定后首翻延迟
#define PAGE_HOLD_INTERVAL_US 1500000LL    // 首翻之后连翻间隔

int  demo_stream_icon_sel(void) { return s_icon_sel; }
bool demo_stream_news_on(void) { return s_news_on; }
// item99:报纸恢复后六项全轮转 VOLM→VOLP→NEWS→CARD→CHEV→GEAR。
static int icon_rot(int cur, int dir) { return (cur + dir + 6) % 6; }
bool demo_stream_wifi_ok(void) { return s_wifi_ok; }
int  demo_stream_volume(void) { return s_volume; }        // 音量百分比
bool demo_stream_icon_pressed(void) { return s_icon_pressed; }
// 卡状态六态(规范第 5 节):0待机 1录音 2识别 3用户上屏 4思考 5回答
// 2026-11-24 bug&spec 第1条真因:s_msg 原仅 64B,回复超 21 汉字即被砍,
// 屏上自然「只看到开头几行」。2026-11-30 单盒案(开发者拍板):双盒借块已删——dyn 堆块只给
// qwen s_reply 聚原文,s_msg 恒静态 1024;剥离只缩不胀,1024 原文剥后恒装得下。
static char s_msg[1024];                     // 最新一句(不分身份,新句顶旧句)
static int64_t s_ds_since;                   // 本轮状态进入时刻:ui_text 判「思考多久」换文案
static volatile int s_msg_from;              // 0=用户 1=agent(决定卡文字色)
static volatile bool s_asr_got;              // 本轮 ASR 已出字(出字即上屏,勿等回复)
static int64_t s_rec_t0;                     // 录音起点(算 02s)
#define ASR_HOLD_US 2000000                  // 用户原话上屏后至少保留 2s,回复文本不抢屏(声音不延迟)
static char s_agent_wait[1024];              // ASR 保留窗内先到的 agent 文本
static volatile bool s_agent_waiting;
static int64_t s_asr_show_us;                // 本轮用户 ASR 上屏时刻
int demo_stream_ui_state(void) {
    int qs = voice_ui();
    if (qs) {
        if (voice_state() == QW_CONNECTING) {          // 连接状态压过上一句残留
            s_rec_t0 = 0;
            return 2;
        }
        if (voice_holding()) {                      // 只有真供 mic 后才算录音
            if (!s_rec_t0) s_rec_t0 = esp_timer_get_time();
            return 1;
        }
        s_rec_t0 = 0;
        if (qs == 2) return 2;                      // 等 mic:连接中浅色,勿被旧错染红
        if (voice_state() == QW_ACTIVE && s_msg[0] && s_msg_from == 2) return 6;
        if (s_msg[0]) return s_msg_from ? 5 : 3;   // ASR 保留期内即使 TTS 已开播,用户原话仍是暖金
        return qs == 3 ? 5 : 0;
    }
    ds_state_t st = ds_state();
    if (st == DS_REC) { if (!s_rec_t0) s_rec_t0 = esp_timer_get_time(); return 1; }
    s_rec_t0 = 0;
    // 开发者 2026-11-25「直接改白」:答话一到就报 5(白),别在 THINK 期先按用户色染黄再转白
    if (st == DS_THINK) return s_asr_got ? (s_msg_from == 1 ? 5 : 3) : 2;
    if (st == DS_PLAY) return 5;
    if (!s_msg[0]) return 0;
    if (s_msg_from == 2) return 6;                // 错误行:卡上标红,与答话一眼可分
    return s_msg_from ? 5 : 3;
}
int demo_stream_rec_secs(void) {
    if (!s_rec_t0) return 0;
    int64_t d = esp_timer_get_time() - s_rec_t0;
    return (int)(d / 1000000);
}
// 当前轮状态的秒数(开发者 2026-11-25 二-1:卡上要给「识别中 3s」这种可见的在动)
int demo_stream_ui_secs(void) {
    if (!s_ds_since) return 0;
    return (int)((esp_timer_get_time() - s_ds_since) / 1000000);
}
// 文字色档:纯文字无色标,全靠色分身份与阶段(开发者 2026-11-25:卡上图标去掉,只留字)
int demo_stream_ui_tone(void) {
    switch (demo_stream_ui_state()) {
    case 1: return 5;                       // 录音:珊瑚
    case 2: return 3;                       // 识别:冰青
    case 3: return 1;                       // 主人原话:暖金
    case 4: return 4;                       // 思考:琥珀
    case 6: return 2;                       // 错误:红
    default: return 0;                      // 待机/答话:象牙白
    }
}
static char s_ui_scratch[128];              // 状态文案暂存;正文态不走它,直取 s_msg 指针(静态 1024)
// 只读指针版:正文态返回 s_msg 本体(会话期堆块/静态兜底皆可),状态文案落 s_ui_scratch。
// 调用方不得改写返回值;指针在下次 msg_store/clear 前有效。
// item95:配网页首次提示条件(卡内第三行用);stream_task 沿触发重贴,ui_text_ref 取文案
static bool prov_hint_now(void) {
    if (s_provisioned < 0) {
        char dv[8], sv[64];
        s_provisioned = (prov_get("prov_done", dv, sizeof(dv)) > 0 && dv[0] == '1') ||
                        (prov_get("ssid", sv, sizeof(sv)) > 0 && sv[0]) ? 1 : 0;
    }
    return s_provisioned == 0 && !s_wifi_ever && esp_timer_get_time() > 10000000LL;
}

const char *demo_stream_ui_text_ref(void) {
    int qs = voice_ui();
    switch (demo_stream_ui_state()) {
    case 0: snprintf(s_ui_scratch, sizeof(s_ui_scratch),
                     prov_hint_now() ? "按住确定键说话\n长按上/下键翻页\n按齿轮扫码配网"
                                     : "按住确定键说话\n长按上/下键翻页"); break;
    // PTT:qwen 会话非播报非按住时卡示「按住说话」;DS 录音仍走原秒数文案
    case 1: snprintf(s_ui_scratch, sizeof(s_ui_scratch), qs ? (voice_holding() ? "录音中 %02d s" : "按住说话") : "正在录音 %02d s", demo_stream_rec_secs()); break;
    case 2:
        if (qs) {
            if (voice_state() == QW_CONNECTING)
                snprintf(s_ui_scratch, sizeof(s_ui_scratch), s_icon_pressed ? "连接中，请按住" : "连接中");
            else if (voice_waiting()) snprintf(s_ui_scratch, sizeof(s_ui_scratch), "准备录音");
            else snprintf(s_ui_scratch, sizeof(s_ui_scratch), "识别中");
        } else {
            snprintf(s_ui_scratch, sizeof(s_ui_scratch), "识别中 %ds", demo_stream_ui_secs());
        }
        break;
    case 4: {                                      // 等久了要给解释与剩余预期,否则像卡死
        int left = 65 - demo_stream_ui_secs();     // 65s 为 THINK 看门狗兜底
        if (left < 0) left = 0;
        if (demo_stream_ui_secs() > 8) snprintf(s_ui_scratch, sizeof(s_ui_scratch), "还在查 再等 %ds", left);
        else snprintf(s_ui_scratch, sizeof(s_ui_scratch), "思考中 %ds", demo_stream_ui_secs());
        break;
    }
    default: return s_msg; break;
    }
    return s_ui_scratch;
}
bool demo_stream_ui_text(char *buf, size_t cap) {
    if (!buf || cap < 2) return false;
    const char *t = demo_stream_ui_text_ref();
    if (!t[0]) return false;
    strncpy(buf, t, cap - 1); buf[cap - 1] = 0;
    return true;
}
// 绘制签名:选中/按下/六态/秒数 任一变化 → 重贴。秒数只在卡上真显示秒的三态(录音1/识别2/思考4)才跳,
// 待机与播报不跳,免每秒整图重刷(开发者 2026-11-25:读秒不该整图刷新,只该改数字)
int demo_stream_ui_sig(void) {
    int st = demo_stream_ui_state();
    int sec = st == 1 ? demo_stream_rec_secs() : (st == 2 || st == 4 ? demo_stream_ui_secs() : 0);
    int sig = ((demo_stream_icon_sel() * 2 + (s_icon_pressed ? 1 : 0)) * 7 + st) * 64 + (sec & 63)
              + (s_news_on ? 65536 : 0);   // 高位:新闻态变→整图重贴(图标在顶栏,非卡区)
    return sig;
}
static volatile bool s_paused;            // 对话激活→停推流收/刷
static inline bool stream_paused(void);   // 前向声明(stream_task 在用)
// ── 音频对话通道(8081,独立于视频 8080) ──
#define AUDIO_PORT   8081
#define PLAY_SR     24000                 // 喇叭 24k 直通(whaletalk 同款):TTS 源本就 24k,删桥接降采样,变声嫌疑链拆除
#define MIC_SR      16000                 // mic/对话期仍 16k:MOSS 下行桥接 48k→16k 不变;对话期喇叭同切 16k(全双工同钟)
#define AUDIO_CHUNK  640                  // 40ms @16k 16bit 单声道(mic 上行)
#define AUDIO_RX_BUF 12288                // 下行缓冲 256ms@24k(48000B/s):吃 WiFi 重传 ~200ms 停顿(实测 retrans/rto)
#define AUDIO_PREFILL 9600                // 预填 200ms@24k 才开播(whaletalk 320ms 减配,堆紧;遥测后可升 15360)
#define AUDIO_BLK    480                  // DMA 整块=240帧×mono 16bit:凑满才写,残块会被 IDF 静默丢(xiaozhi 实测 erratum)
static TaskHandle_t s_audio_task;
static volatile bool s_audio_run;
static void audio_start(void);
static void audio_stop(void);

// 焦点高亮:旧 LVGL 控件(已藏);待机选项由 s_icon_sel 记,icon 绘制后按它出选中色
// ── DS 对话记录(气泡用):只留最新一句,不分用户/agent(开发者 2026-11-23) ──
// 假流式(bug&spec 第1条):答话每页固定停留 4s,翻到末页停住
#define CARD_PAGE_MS 4000
static volatile uint32_t s_play_bytes;            // 本轮 TTS 已播 PCM 字节
static int64_t s_card_due_us;                     // 本页翻页时刻
static volatile bool s_msg_dirty;
// Markdown 符号剥除(bug&spec 第3条):本板 17px 字模不渲染 MD,留着只显示 ** # ` 之类脏符号。
// 只剥标记本身、内容一字不动;双字节字符原样透传,不碰 UTF-8 边界。
// 2026-11-25 扩:链接留文字丢 url、删除线、表格竖线、分隔线、单星号斜体。
// deepseek.c 入史前也调本函数,故全屏文字页一并干净。
void demo_stream_md_strip(const char *src, char *dst, size_t cap) {
    size_t o = 0; bool bol = true;                      // bol=行首
    for (const char *p = src; *p && o + 8 < cap; ) {
        if (*p == '*' && p[1] == '*') { p += 2; continue; }        // 粗体 **
        if (*p == '_' && p[1] == '_') { p += 2; continue; }        // 粗体 __
        if (*p == '~' && p[1] == '~') { p += 2; continue; }        // 删除线 ~~
        if (*p == '[') {                                           // 链接 [文字](url) → 文字
            const char *q = strchr(p, ']');
            if (q && q[1] == '(') {
                const char *r = strchr(q, ')');
                if (r) {
                    for (const char *t = p + 1; t < q && o + 8 < cap; t++) dst[o++] = *t;
                    p = r + 1; bol = false; continue;
                }
            }
        }
        if (*p == '|') { p++; continue; }                          // 表格竖线
        if (bol && p[0] == '-' && p[1] == '-' && p[2] == '-') {     // 分隔线 ---
            while (*p == '-' || *p == ' ') p++;
            continue;
        }
        if (*p == '`') { p++; continue; }                          // 行内/围栏反引号
        if (bol && *p == '#') { while (*p == '#' || *p == ' ') p++; bol = false; continue; }  // 标题 #
        if (bol && *p == '>') { p++; while (*p == ' ') p++; continue; }                       // 引用 >
        if (bol && (*p == '-' || *p == '*' || *p == '+') && p[1] == ' ') {                    // 列表符 → 中点
            dst[o++] = (char)0xE3; dst[o++] = (char)0x83; dst[o++] = (char)0xBB;             // U+30FB
            p += 2; bol = false; continue;
        }
        if (bol && *p >= '1' && *p <= '9') {                       // 有序列表 1. → 中点
            const char *q = p; while (*q >= '0' && *q <= '9') q++;
            if (*q == '.' && q[1] == ' ') {
                dst[o++] = (char)0xE3; dst[o++] = (char)0x83; dst[o++] = (char)0xBB;
                p = q + 2; bol = false; continue;
            }
        }
        if (*p == '*' &&                                            // 单星号斜体;数字间的乘号留着
            !(p > src && p[-1] >= '0' && p[-1] <= '9' && p[1] >= '0' && p[1] <= '9')) {
            p++; continue;
        }
        if (*p == '\n') { dst[o++] = *p++; bol = true; continue; }
        dst[o++] = *p++; bol = false;
    }
    dst[o] = 0;
}

static void msg_copy_trunc(char *dst, size_t cap, const char *txt) {
    size_t n = strlen(txt); if (n > cap - 1) n = cap - 1;
    while (n && (((unsigned char)txt[n]) & 0xC0) == 0x80) n--;   // 勿劈开 UTF-8 尾字
    memcpy(dst, txt, n); dst[n] = 0;
}
static void msg_copy_clean(char *dst, size_t cap, const char *txt) {
    char clean[1024 + 64];    // 单盒案:dyn 原文上限 1024,剥后更短,1088 栈恒够;调用栈最深 qw_task 8192
    demo_stream_md_strip(txt, clean, sizeof(clean));
    msg_copy_trunc(dst, cap, clean);
}

// preserve_growth 用于流式字幕:同一句只是在尾部变长时保留当前页;
// 新句、身份切换或内容被改写时仍回第一页。
static void msg_store_ex(char *dst, size_t cap, const char *txt, bool preserve_growth) {
    char clean[1024 + 64];    // 同上:栈 1088B,免静态 .bss
    demo_stream_md_strip(txt, clean, sizeof(clean));
    bool grow = false;
    if (preserve_growth && dst[0]) {
        size_t oldn = strlen(dst);
        grow = strlen(clean) >= oldn && memcmp(clean, dst, oldn) == 0;
    }
    msg_copy_trunc(dst, cap, clean);
    s_msg_dirty = true;
    if (!grow) {
        s_page_manual = false;
        s_card_due_us = 0;
        demo_playback_card_reset();          // 新一句:台词卡回到第一页
    } else {
        demo_playback_bubble_refresh();      // 流式变长:保留页码,只重贴
    }
}
static void msg_store(char *dst, size_t cap, const char *txt) {
    msg_store_ex(dst, cap, txt, false);
}
static void ui_show_subtitle(bool is_bot, const char *txt);
static bool asr_hold_active(int64_t now) {
    return s_asr_show_us && now - s_asr_show_us < ASR_HOLD_US;
}
static void msg_promote_agent_wait(void) {
    if (!s_agent_waiting || !s_asr_show_us) return;
    if (!asr_hold_active(esp_timer_get_time())) {
        s_agent_waiting = false;
        s_asr_show_us = 0;
        s_msg_from = 1;
        msg_store_ex(s_msg, sizeof(s_msg), s_agent_wait, false);
        ui_show_subtitle(true, s_agent_wait);
        demo_playback_bubble_refresh();
    }
}
bool demo_stream_msg(int who, char *buf, size_t cap) {
    (void)who;                                   // 只显最新一句,不身份分框
    const char *src = s_msg;
    if (!src[0] || cap < 2) return false;
    strncpy(buf, src, cap - 1); buf[cap - 1] = 0;
    return true;
}
bool demo_stream_msg_dirty(void) { bool d = s_msg_dirty; s_msg_dirty = false; return d; }
// 开发者 2026-11-24 令:进屏保即清台词卡文字;全屏文字页内容与对话历史不动
void demo_stream_msg_clear(void) {
    s_agent_waiting = false;
    s_asr_show_us = 0;
    s_page_manual = false;
    s_card_due_us = 0;
    if (!s_msg[0]) return;
    s_msg[0] = 0;
    s_msg_from = 0;
    s_msg_dirty = true;
    demo_playback_card_reset();          // 游标归位,免留末页偏移
    ESP_LOGI("stream", "msg card cleared");
    demo_playback_bubble_refresh();     // 立刻重贴,勿等下一次 tick
}

// 文本→灰度画布(0=空,1..15=A4 值):按字节宽折行、无头无尾、字形垂直居中于行高。
// w/h 目标框, line_h 行高, max_lines 最多行数。返回用掉的行数。
int demo_stream_text_canvas(const char *txt, uint8_t *cv, int w, int h, int line_h, int max_lines) {
    extern const lv_font_t yumenBold17;
    const lv_font_t *ft = &yumenBold17;
    memset(cv, 0, (size_t)w * h);
    int line = 0, x = 0;
    const unsigned char *p = (const unsigned char *)txt;
    while (*p && line < max_lines) {
        uint32_t cp = *p++;
        if (cp == '\n') { line++; x = 0; continue; }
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
        bool ok = lv_font_get_glyph_dsc(ft, &g, cp, 0);
        if (!ok || g.is_placeholder) { x += 8; continue; }
        int adv = g.adv_w;          // LVGL9 fmt_txt:adv_w 已是像素(实测 17),再右移 4 会成 1px 挤字
        if (x + adv > w) { if (x == 0) break; line++; x = 0; if (line >= max_lines) break; }
        const uint8_t *bm = (const uint8_t *)lv_font_get_glyph_static_bitmap(&g);
        if (bm && g.format == LV_FONT_GLYPH_FORMAT_A4) {
            int bx = x + g.ofs_x;
            int by = line * line_h + (line_h - (int)g.box_h) / 2;   // 墨迹居中于行
            for (int gy = 0; gy < g.box_h; gy++) {
                int py = by + gy;
                if (py < 0 || py >= h) continue;
                for (int gx = 0; gx < g.box_w; gx++) {
                    int px = bx + gx;
                    if (px < 0 || px >= w) continue;
                    uint32_t bit = (uint32_t)(gy * g.box_w + gx) * 4;
                    int val = (bm[bit >> 3] >> (4 - (bit & 7))) & 0xF;
                    if (val) cv[py * w + px] = (uint8_t)val;
                }
            }
        }
        x += adv;
    }
    return line + 1;
}

static void ui_apply_focus(void) {
    if (!s_btn_talk || !s_btn_vol) return;
    lv_obj_set_style_border_width(s_btn_talk, 0, 0);
    lv_obj_set_style_border_width(s_btn_vol, 0, 0);
}

// 对话字幕缓冲:text_task(音频线程)写 dirty,本函数(LVGL线程)捡去 set_text
static lv_obj_t *s_lab_user, *s_lab_bot;
static char s_sub_user[201], s_sub_bot[201];
static volatile bool s_sub_user_dirty, s_sub_bot_dirty;
// DeepSeek 轮次状态行(同 dirty 机制):ds 任意线程写,LVGL 线程捡
static char s_ds_status[201];
static volatile bool s_ds_status_dirty;
// 开发者定案:对话按钮文字即状态灯——按钮文案随轮次换,点色同步。
static void ds_ui_update(void) {
    const char *txt = "对话";
    uint32_t col = 0x505058;
    if (voice_busy()) {                        // qwen 会话优先(PTT 终案)
        int qs = voice_ui();
        // PTT:待说话示「按住说话」中性色,真供 mic 录音才红,播报绿
        if (qs == 3)      { txt = "回答中"; col = 0x30C080; }
        else if (qs == 2) { txt = "连接中"; col = 0xFFB020; }
        else if (voice_holding()) { txt = "录音中"; col = 0xFF5A5A; }
        else                  { txt = "按住说话"; col = 0x8890A0; }
    } else switch (ds_state()) {
    case DS_REC:   txt = "录音中"; col = 0xFF5A5A; break;   // 红:REC
    case DS_THINK: txt = strstr(s_ds_status, "识别") ? "识别中" : "思考中";
                   col = 0xFFB020; break;                   // 橙:上云两段
    case DS_PLAY:  txt = "回答中"; col = 0x30C080; break;   // 绿:喇叭播答
    default:       if (s_ds_status[0] && strstr(s_ds_status, "失败")) {
                       txt = "出错了"; col = 0xA03040;      // 错误驻留,细节看小字行
                   }
                   break;
    }
    if (s_lab_talk) lv_label_set_text(s_lab_talk, txt);
    if (s_dot) lv_obj_set_style_bg_color(s_dot, lv_color_hex(col), 0);
}
static void ui_show_subtitle(bool is_bot, const char *txt);   // 前向:ds_notify 在用

// deepseek.c 调:0=状态行(s_lab_sub) 1=开发者字幕 2=鱼鱼字幕
void demo_stream_ds_notify(int kind, const char *txt) {
    // 2026-11-23:LVGL 字幕标签已按"纯立绘"令全藏,板上显字只走立绘层气泡;
    // dirty 是一次性的,故每次出字都显式强贴一次,勿依赖它。
    if (kind == 1) { s_asr_show_us = esp_timer_get_time(); s_agent_waiting = false;
                     s_msg_from = 0; s_asr_got = true; msg_store(s_msg, sizeof(s_msg), txt ? txt : "");
                     ui_show_subtitle(false, txt); demo_playback_bubble_refresh(); return; }
    if (kind == 2) {
        if (asr_hold_active(esp_timer_get_time())) {
            msg_copy_clean(s_agent_wait, sizeof(s_agent_wait), txt ? txt : "");
            s_agent_waiting = true;               // 声音照常播,文字等用户原话满 2s 再上屏
            ui_show_subtitle(true, txt);
            return;
        }
        s_agent_waiting = false; s_asr_show_us = 0;
        s_msg_from = 1; msg_store_ex(s_msg, sizeof(s_msg), txt ? txt : "", true);
        ui_show_subtitle(true, txt); demo_playback_bubble_refresh(); return;
    }
    if (kind == 3) { s_agent_waiting = false; s_asr_show_us = 0;
                     s_msg_from = 2; msg_store(s_msg, sizeof(s_msg), txt ? txt : "");   // 错误:卡上标红
                     ui_show_subtitle(true, txt); demo_playback_bubble_refresh(); return; }
    strncpy(s_ds_status, txt ? txt : "", sizeof(s_ds_status) - 1);
    s_ds_status[sizeof(s_ds_status) - 1] = 0;
    s_ds_status_dirty = true;
}

// 刷新底部电量/音量显示(周期或事件后调)
static void ui_refresh_status(void) {
    if (s_lab_bat) {
        char b[16];
        int soc = bsp_battery_soc();
        snprintf(b, sizeof(b), soc >= 0 ? "%d%%" : "--%%", soc);
        lv_label_set_text(s_lab_bat, b);
    }
    if (s_lab_vol) {
        char v[16];
        snprintf(v, sizeof(v), "音量%d", s_volume);
        lv_label_set_text(s_lab_vol, v);
    }
    // 捡字幕 dirty(LVGL线程内安全 set_text)
    if (s_sub_user_dirty && s_lab_user) {
        s_sub_user_dirty = false; lv_label_set_text(s_lab_user, s_sub_user);
    }
    if (s_sub_bot_dirty && s_lab_bot) {
        s_sub_bot_dirty = false; lv_label_set_text(s_lab_bot, s_sub_bot);
    }
    if (s_ds_status_dirty && s_lab_sub) {
        s_ds_status_dirty = false; lv_label_set_text(s_lab_sub, s_ds_status);
        ds_ui_update();                    // 对话按钮文案+点色随状态换
    }
}

// 对话字幕上屏:鱼鱼话下行白字、开发者话上行灰字(角色行分色,不加名字)。
// is_bot:1=鱼鱼(下行 s_lab_bot) 0=开发者(上行 s_lab_user)
static void ui_show_subtitle(bool is_bot, const char *txt) {
    char *buf = is_bot ? s_sub_bot : s_sub_user;
    size_t n = strlen(txt); if (n > 200) n = 200;
    while (n > 0 && (((unsigned char)txt[n]) & 0xC0) == 0x80) n--;   // 勿劈开 UTF-8 尾字
    memcpy(buf, txt, n); buf[n] = 0;
    if (is_bot) s_sub_bot_dirty = true; else s_sub_user_dirty = true;
}

static void on_got_ip(void *a, esp_event_base_t b, int32_t id, void *d) {
    ip_event_got_ip_t *e = d;
    ESP_LOGI("stream", "IP: " IPSTR, IP2STR(&e->ip_info.ip));
    s_wifi_ok = true;
    s_wifi_ever = true;
    { char ip[16]; snprintf(ip, sizeof(ip), IPSTR, IP2STR(&e->ip_info.ip)); prov_on_sta_ip(ip); }
    ds_sntp_start();                            // SNTP 对时:新闻 prompt 日期锚(2026-12-02 幻觉根修)
}
static void on_wifi_disc(void *a, esp_event_base_t b, int32_t id, void *d) {
    if (prov_active()) return;   // r40:配网页 AP 兜底期间不自动重连 STA,否则 init↔auth 风暴堵死 scan
    s_wifi_ok = false;
    esp_wifi_connect();
}

static esp_err_t wifi_start(void) {
    // NVS + netif + 默认事件循环缺一不可;esp_netif_create_default_wifi_sta 依赖它们,
    // 缺了会 ESP_ERROR_CHECK abort(白屏后复位即此)。
    esp_err_t e = demo_radio_nvs_prepare();
    if (e != ESP_OK) return e;
    prov_migrate_v18();                          // v1.8:magpie 默认迁移,NVS 刚就绪
    e = demo_radio_network_prepare();
    if (e != ESP_OK) return e;
    esp_netif_t *n = esp_netif_next(NULL);
    while (n && esp_netif_get_ifkey(n) != NULL &&
           strcmp(esp_netif_get_ifkey(n), "WIFI_STA_DEF")) n = esp_netif_next(n);
    if (n) { s_netif = n; ESP_LOGI("stream","reuse sta netif"); }
    else {
        s_netif = esp_netif_create_default_wifi_sta();
        if (!s_netif) return ESP_ERR_NO_MEM;
    }
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    e = esp_wifi_init(&ic);
    if (e != ESP_OK && e != ESP_ERR_WIFI_INIT_STATE) return e;
    e = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                            on_wifi_disc, NULL, &s_ev_wifi);
    if (e != ESP_OK) return e;
    e = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                            on_got_ip, NULL, &s_ev_ip);
    if (e != ESP_OK) return e;
    wifi_config_t c = {0};
    strlcpy((char*)c.sta.ssid, CONFIG_DEMO_WIFI_SSID, sizeof(c.sta.ssid));
    strlcpy((char*)c.sta.password, CONFIG_DEMO_WIFI_PASSWORD, sizeof(c.sta.password));
    {   // 配网页存过的凭据优先(2026-11-23 齿轮配网)
        char v[64];
        // item123:凭据走防线——乱码/非法 WPA2 长度按未配网,保持 CONFIG 默认(无默认则不联网,
        // 由齿轮配网页 AP 兜底),不再让坏凭据把 STA 钉死在 auth 风暴里。
        if (prov_wifi_cred((char *)c.sta.ssid, sizeof(c.sta.ssid),
                           (char *)c.sta.password, sizeof(c.sta.password)))
            ESP_LOGI("stream", "wifi cred from nvs");
    }
    e = esp_wifi_set_mode(WIFI_MODE_STA);
    if (e != ESP_OK && e != ESP_ERR_WIFI_INIT_STATE) return e;
    e = esp_wifi_set_config(WIFI_IF_STA, &c);
    if (e != ESP_OK) return e;
    e = esp_wifi_start();
    if (e != ESP_OK && e != ESP_ERR_WIFI_INIT_STATE) return e;
    // 省电模式会让收包延迟到数百 ms(实测 ping 306ms),推帧必须关掉。
    esp_wifi_set_ps(WIFI_PS_NONE);
    return esp_wifi_connect();
}

// ── 主任务:喂本地轮播并刷状态;WiFi 通后守护监听 :8080,PC 接入自动抢占 ──
static void stream_task(void *arg) {
    (void)arg;
    // 看门狗(2026-11-26 冻结案):5s 不喂即 panic 收尸——应用层互等死锁再犯必有全尸可验,
    // 不再是无 panic 全哑。panic 后自动重启,板有电池亦能自复。
    esp_task_wdt_add(NULL);
    esp_err_t we = wifi_start();               // WiFi 只为 DeepSeek 云端 API
    if (we != ESP_OK) ESP_LOGW("stream", "wifi start %s", esp_err_to_name(we));
    static bool st_done;                       // 自检:循环内一次性触发,勿阻塞(无网时不能卡住播片)
    bool hold_prev = false;
    ds_state_t st_prev = DS_IDLE;
    int64_t st_since = esp_timer_get_time();
    int64_t last_ui = 0;
    while (s_run) {
        esp_task_wdt_reset();                    // item103:循环顶固定喂狗,防长绘制/网络段把狗饿死
        if (!st_done && s_wifi_ok && !prov_active()) {   // 配网页优先:勿在 AP 启动窗口并起 TLS 自检
            if (voice_busy()) st_done = true;    // qwen 会话期勿并起自检(堆峰无兜底,判官审查 2026-11-25)
            else {
                st_done = true;
                esp_task_wdt_delete(NULL);    // 自检同步走网络可数十秒,超 5s 狗限:摘狗跑,毕即复挂
                s_selftest_busy = true;
                // 自检同步阻塞 stream_task 十几秒(ASR 20s 超时+magpie 重试),期间不喂 tick:
                // 屏不刷、按键看着像失灵。先贴「初始化」再阻塞,结束即清。
                demo_stream_ds_notify(0, "初始化…");
                demo_stream_ds_notify(3, "初始化…");
                demo_playback_bubble_refresh();
                demo_playback_tick();
                ds_selftest();
                demo_stream_ds_notify(0, "");
                demo_stream_msg_clear();
                demo_playback_bubble_refresh();
                demo_playback_tick();
                s_selftest_busy = false;
                esp_task_wdt_add(NULL);
            }   // 等 IP 后静音走一遍 ASR
        }
        bool hold = s_page_on || ds_state() != DS_IDLE || voice_busy();
        demo_playback_hold(hold);
        if (hold_prev && !hold) demo_playback_touch();   // 对话/全屏页结束:2 分钟计时重起
        hold_prev = hold;
        msg_promote_agent_wait();              // ASR 原话满 2s 后放行已到回复文字
        // v1.4 长按 UP/DOWN 连翻:LONG 后 800ms 首翻、之后 1.5s/页,松手即停;只在台词卡有内容时生效
        if (s_page_hold && demo_playback_card_adv() > 0) {
            int64_t nw = esp_timer_get_time();
            if (s_page_next_us && nw >= s_page_next_us) {
                s_page_next_us = nw + PAGE_HOLD_INTERVAL_US;
                if (s_page_hold == 1) demo_playback_card_prev_page();
                else                  demo_playback_card_next_page();
                demo_playback_bubble_refresh();
                ESP_LOGI("stream", "page hold flip dir=%d", s_page_hold);
            }
        }
        // 流式字幕 + 自动翻页兜底:agent 文本在屏且有下页即按页停留翻页;
        // 不再以 TTS 仍在播为门槛,否则 transcript 在播完瞬间到达时永远停在第一页。
        if (!s_page_manual && !s_page_hold && demo_stream_ui_state() == 5 && demo_playback_card_more()) {
            int64_t nw = esp_timer_get_time();
            if (s_card_due_us == 0) {
                s_card_due_us = nw + (int64_t)CARD_PAGE_MS * 1000LL;
            } else if (nw >= s_card_due_us) {
                demo_playback_card_next_page();
                s_card_due_us = 0;
                demo_playback_bubble_refresh();
                bsp_btn_ev_t unused = BSP_BTN_CLICK; (void)unused;
            }
        } else if (demo_stream_ui_state() != 5) {
            s_card_due_us = 0;
        }
        demo_playback_tick();
        int64_t now = esp_timer_get_time();
        // item95:配网页提示沿(未配网+超10s未连)变化时强制重贴状态卡卡,免等下一次签名变化才上屏
        { static bool s_hint_last;
          bool h = prov_hint_now();
          if (h != s_hint_last) { s_hint_last = h; demo_playback_bubble_refresh(); } }
        ds_state_t st = ds_state();
        if (st != st_prev) { st_prev = st; st_since = now; s_ds_since = now; }
        // 2026-11-25:看门狗与网络超时对齐。原 45s 比 chat 的 60s 超时短,前 45s 喊停、
        // 读循环不听,白等后 15s,用户见「识别中」62s。改 65s:让网络自己先超时报错。
        else if ((st == DS_THINK && now - st_since > 65000000) ||    // 上云卡住 65s 即收轮
                 (st == DS_PLAY && now - st_since > 120000000)) {    // 播报:1024B≈340汉字≈68-85s,
                                                                     // 原 60s 会掐尾(2026-11-25 审查),抬到 120s
            ESP_LOGW("stream", "ds stuck %d, abort", (int)st);
            ds_turn_abort();
            st_prev = DS_IDLE; st_since = now;
        }
        if (now - last_ui > 300000) { last_ui = now; ui_refresh_status(); }
        // WiFi 断链重试守卫(2026-11-27 断网案):on_wifi_disc 单次 esp_wifi_connect 返回码被忽略,
        // AP 一时不可达即永久沉默断网——板活键通但云端全死,用户所见「按 OK 无效果」。
        // 守卫:脱网每 5s 重试一次,指数退让封顶 60s,日志留痕。
        static int64_t next_wifi_retry;
        static int backoff_s = 5;
        if (!s_wifi_ok && now >= next_wifi_retry) {
            esp_err_t we = esp_wifi_connect();
            ESP_LOGW("stream", "wifi retry r=%s backoff=%ds", esp_err_to_name(we), backoff_s);
            backoff_s = backoff_s < 60 ? backoff_s * 2 : 60;
            next_wifi_retry = now + (int64_t)backoff_s * 1000000;
        }
        if (s_wifi_ok) backoff_s = 5;
        // item98 知乎热榜定时搭话(试做,默认关):只在屏保/黑屏空闲时抓;抓不到本轮跳过不退回其它源。
        // item101 修:skip 不再空烧一个间隔——条件不满足/抓取失败只 60s 后重试;真发起 ds_turn_text 才按间隔重置。
        {
            static int64_t next_zh;
            extern bool prov_news_on(void);
            extern void ds_turn_text(const char *txt);
            extern bool ds_zhihu_try(void);
            extern bool ds_ready(void);
            s_news_on = prov_news_on();
            if (!s_news_on) next_zh = 0;         // 关→开:从零起算
            if (s_news_on && now >= next_zh) {
                extern int prov_news_int_min(void);
                bool can = s_wifi_ok && demo_playback_can_prefetch() && !s_page_on &&
                           ds_state() == DS_IDLE && !voice_busy() &&
                           !prov_active() && ds_ready();
                if (can) {
                    ESP_LOGI("stream", "zhihu round start (saver idle)");
                    if (ds_zhihu_try()) {
                        next_zh = now + (int64_t)prov_news_int_min() * 60000000LL;   // 真发起才按间隔重置
                        demo_playback_wake_remote();     // 到点亮屏
                        vTaskDelay(pdMS_TO_TICKS(500));
                        ds_turn_text("");                // 空串=走知乎搭话材料 prompt
                    } else {
                        next_zh = now + 60000000LL;      // 抓取失败/无选条:60s 后重试,不空烧间隔
                        ESP_LOGI("stream", "zhihu round skip(no pick) retry 60s");
                    }
                } else {
                    next_zh = now + 60000000LL;          // 条件未满足:60s 后再看(等 WiFi/屏保)
                    ESP_LOGI("stream", "zhihu skip: wifi=%d prefetch=%d page=%d ds=%d qw=%d retry 60s",
                             (int)s_wifi_ok, (int)demo_playback_can_prefetch(), (int)s_page_on,
                             (int)ds_state(), (int)voice_busy());
                }
            }
        }
        static int64_t last_hb;
        if (now - last_hb > 5000000) {               // 心跳:锁可用性/状态(诊「键无反应」)
            last_hb = now;
            bool got = bsp_lvgl_lock(0);
            if (got) bsp_lvgl_unlock();
            ESP_LOGI("stream", "hb lvgl_lock=%d hold=%d page=%d ds=%d wifi=%d heap=%u",
                     (int)got, (int)s_page_on, demo_playback_mode(), (int)ds_state(),
                     (int)s_wifi_ok,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
        }
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    esp_task_wdt_delete(NULL);
    vTaskDelete(NULL);
}

void demo_stream_enter(void) {
    vol_load();                             // 2026-12-09:NVS 音量恢复(默认 100,只降不升)
    ds_hist_init();                         // 会话史不依赖 DeepSeek key,进页前一次性绑定/扫描
    g_lcd_flush_skip = true;                // 本页默认由立绘直写占屏
    // 裸屏:Stream 页脱离 LVGL 重绘——LVGL 每次 flush 会盖掉 draw_bitmap 直写帧。
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);
    lv_obj_set_style_border_width(s_scr, 0, 0);
    // 下方 240~320 共 80px:UI 区(上文字 0~52 + 一行三控件 54~78)。
    extern const lv_font_t yumenBold17;      // 开发者 2026-11-20 令:换粗体17px/bpp4
    const lv_font_t *ft = &yumenBold17;
    // ── 文字区:对话字幕两行(上开发者灰/下鱼鱼白)。待机时合一句提示。 ──
    s_lab_user = lv_label_create(s_scr);      // 上行 y242:开发者话,灰
    lv_obj_set_style_text_font(s_lab_user, ft, 0);
    lv_obj_set_style_text_color(s_lab_user, lv_color_hex(0x9A9AA8), 0);
    lv_obj_set_pos(s_lab_user, 8, 242);
    lv_obj_set_size(s_lab_user, 224, 22);
    // 单行省略(2026-11-20):默认 WRAP 会把长句折成多行,22px 高框内叠成一坨(「多行重叠」真凶)
    lv_label_set_long_mode(s_lab_user, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_lab_user, "推流就绪");
    s_lab_bot = lv_label_create(s_scr);       // 下行 y266:鱼鱼话,白
    lv_obj_set_style_text_font(s_lab_bot, ft, 0);
    lv_obj_set_style_text_color(s_lab_bot, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_pos(s_lab_bot, 8, 266);
    lv_obj_set_size(s_lab_bot, 224, 22);
    lv_label_set_long_mode(s_lab_bot, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_lab_bot, "状态:待机");
    s_lab_text = s_lab_bot;                   // 兼容旧引用(状态文本)
    s_lab_sub = lv_label_create(s_scr);
    lv_obj_set_style_text_font(s_lab_sub, ft, 0);
    lv_obj_set_style_text_color(s_lab_sub, lv_color_hex(0x888888), 0);
    lv_obj_set_pos(s_lab_sub, 8, 292);
    lv_obj_set_size(s_lab_sub, 224, 0);
    // 分隔线
    lv_obj_t *sep = lv_obj_create(s_scr);
    lv_obj_set_size(sep, 240, 1);
    lv_obj_set_pos(sep, 0, 290);
    lv_obj_set_style_bg_color(sep, lv_color_hex(0x32323C), 0);
    lv_obj_set_style_border_width(sep, 0, 0);
    // ── 控件行 y 294~318 ──
    // 对话(宽,左)
    s_btn_talk = lv_obj_create(s_scr);
    lv_obj_set_pos(s_btn_talk, 4, 294);
    lv_obj_set_size(s_btn_talk, 104, 24);
    lv_obj_set_style_radius(s_btn_talk, 4, 0);
    lv_obj_set_style_pad_all(s_btn_talk, 0, 0);
    lv_obj_set_style_bg_color(s_btn_talk, lv_color_hex(0x1E1E2C), 0);
    s_dot = lv_obj_create(s_btn_talk);
    lv_obj_set_size(s_dot, 8, 8); lv_obj_align(s_dot, LV_ALIGN_LEFT_MID, 8, 0);
    lv_obj_set_style_radius(s_dot, 4, 0);
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(0x505058), 0);
    lv_obj_set_style_border_width(s_dot, 0, 0);
    s_lab_talk = lv_label_create(s_btn_talk);
    lv_obj_set_style_text_font(s_lab_talk, ft, 0);
    lv_obj_set_style_text_color(s_lab_talk, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(s_lab_talk, "对话");
    lv_obj_align(s_lab_talk, LV_ALIGN_CENTER, 8, 0);
    // 音量(中)
    s_btn_vol = lv_obj_create(s_scr);
    lv_obj_set_pos(s_btn_vol, 112, 294);
    lv_obj_set_size(s_btn_vol, 60, 24);
    lv_obj_set_style_radius(s_btn_vol, 4, 0);
    lv_obj_set_style_pad_all(s_btn_vol, 0, 0);
    lv_obj_set_style_bg_color(s_btn_vol, lv_color_hex(0x1E1E2C), 0);
    s_lab_vol = lv_label_create(s_btn_vol);
    lv_obj_set_style_text_font(s_lab_vol, ft, 0);
    lv_obj_set_style_text_color(s_lab_vol, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(s_lab_vol, "音量");
    lv_obj_align(s_lab_vol, LV_ALIGN_CENTER, 0, 0);
    // 电量(右,不可选)
    lv_obj_t *bat = lv_obj_create(s_scr);
    lv_obj_set_pos(bat, 176, 294);
    lv_obj_set_size(bat, 60, 24);
    lv_obj_set_style_radius(bat, 4, 0);
    lv_obj_set_style_pad_all(bat, 0, 0);
    lv_obj_set_style_bg_color(bat, lv_color_hex(0x181820), 0);
    s_lab_bat = lv_label_create(bat);
    lv_obj_set_style_text_font(s_lab_bat, ft, 0);
    lv_obj_set_style_text_color(s_lab_bat, lv_color_hex(0xAAAAAA), 0);
    lv_label_set_text(s_lab_bat, "--%");
    lv_obj_align(s_lab_bat, LV_ALIGN_CENTER, 0, 0);
    s_focus = 0;
    ui_apply_focus();
    ui_refresh_status();
    // 开发者 2026-11-20 令:推流页纯立绘——全部 LVGL 控件(字幕/分隔线/按钮/电量)藏起,
    // 屏 y240..320 由立绘直写盖满,LVGL 侧不可见故 flush 不再回画 UI。
    for (int i = 0, n = (int)lv_obj_get_child_count(s_scr); i < n; i++)
        lv_obj_add_flag(lv_obj_get_child(s_scr, i), LV_OBJ_FLAG_HIDDEN);
    s_run = true; s_wifi_ok = false;
    ESP_LOGI("stream", "boot reason=%d (%s)", (int)esp_reset_reason(),
             esp_reset_reason() == ESP_RST_TASK_WDT ? "task_wdt" :
             esp_reset_reason() == ESP_RST_INT_WDT ? "int_wdt" :
             esp_reset_reason() == ESP_RST_PANIC ? "panic" :
             esp_reset_reason() == ESP_RST_BROWNOUT ? "brownout" :
             esp_reset_reason() == ESP_RST_POWERON ? "poweron" : "other");
    // WiFi 初始化在 stream_task 内,勿在此处(持 LVGL 锁)做。
    xTaskCreate(stream_task, "stream", 8192, NULL, 5, &s_task);   // 6144 在重编版被日志深链压穿 48B(栈保护 fault),升 6144;
    // 2026-11-20: 再升 8192——pb_ui_init 走顶层 lv_font_get_glyph_dsc(多两层帧)
    // 复压穿 canary 触发 abort(模拟器 trace: tick 切换时 abort 实证)
    audio_start();              // 音频通道常开:推流页进就起,TTS 也能随时出声
    lv_screen_load(s_scr);
}

// ── 音频任务:只留 DeepSeek 录音上行与 TTS 播答(2026-11-23 设计决定,删 MOSS 桥接) ──
static uint8_t s_ds_line[AUDIO_BLK * 4];   // DS 播放行缓冲 1920B
static size_t s_ds_tail;                   // 行缓冲内残块字节数(不足一块留下轮)

static void audio_task_exit(void) {
    s_audio_run = false; s_audio_task = NULL;
    vTaskDelete(NULL);
}

static void audio_task(void *arg) {
    (void)arg;
    int16_t *mic = malloc(AUDIO_CHUNK * 2);
    if (!mic) { audio_task_exit(); return; }
    if (bsp_audio_init() != ESP_OK || bsp_audio_set_format(PLAY_SR, 16, 1) != ESP_OK) {
        ESP_LOGE("stream", "audio init/fmt fail"); free(mic); audio_task_exit(); return;
    }
    bsp_audio_set_volume((uint8_t)s_volume);
    esp_task_wdt_add(NULL);
    uint32_t cur_sr = PLAY_SR;
    while (s_audio_run) {
        esp_task_wdt_reset();
        ds_state_t st = ds_state();
        bool xz_on = v_xz() && xz_busy();
        bool qw_on = !xz_on && qw_busy();
        // qwen/rt 会话期锁 16k(上行直通 mic);DS 录音 16k;余 24k(TTS/待机)
        uint32_t want_sr = (st == DS_REC || qw_on || xz_on) ? MIC_SR : ds_play_rate();
        if (want_sr != cur_sr && st != DS_PLAY && !qw_playing() && !xz_playing()) {  // 只在静默期切,句中切爆音
            if (bsp_audio_set_format(want_sr, 16, 1) == ESP_OK) {
                cur_sr = want_sr;
                bsp_audio_set_volume((uint8_t)s_volume);
            } else {
                ESP_LOGW("stream", "audio set_format(%d) 失败(维持 %d)", (int)want_sr, (int)cur_sr);
            }
        }
        bool xz_did_io = false;
        if (xz_on) {
            // ── v1.9-new 小智语音:仅聆听期读 mic,连接/播报期让喇叭写不被 40ms 读阻塞 ──
            bool got_mic = false;
            if (xz_want_mic()) {
                got_mic = bsp_audio_read(mic, AUDIO_CHUNK * 2) == ESP_OK;
                xz_did_io = got_mic;
            }
            xz_audio_tick(got_mic ? mic : NULL, got_mic ? AUDIO_CHUNK * 2 : 0, cur_sr);
            if (xz_play_muted()) s_ds_tail = 0;
            size_t n = xz_play_drain(s_ds_line + s_ds_tail, sizeof(s_ds_line) - s_ds_tail);
            s_play_bytes += (uint32_t)n;
            s_ds_tail += n;
            if (xz_play_muted()) s_ds_tail = 0;
            else if (s_ds_tail >= AUDIO_BLK) {
                size_t w = s_ds_tail - (s_ds_tail % AUDIO_BLK);
                if (bsp_audio_write(s_ds_line, w) == ESP_OK) xz_did_io = true;
                else ESP_LOGW("stream", "audio write fail %u B", (unsigned)w);
                memmove(s_ds_line, s_ds_line + w, s_ds_tail - w);
                s_ds_tail -= w;
            }
        } else if (qw_on) {
            // ── Qwen realtime 通路(2026-11-25):mic 常读保 RX 队列不溢,帧交 qwen(门控在内) ──
            bool got_mic = bsp_audio_read(mic, AUDIO_CHUNK * 2) == ESP_OK;
            qw_audio_tick(got_mic ? mic : NULL, got_mic ? AUDIO_CHUNK * 2 : 0, cur_sr);
            if (qw_play_muted()) {
                s_ds_tail = 0;
            }
            // 下行:qw_play_drain 出 16k PCM,走与 DS 同一行缓冲/整块写
            size_t n = qw_play_drain(s_ds_line + s_ds_tail, sizeof(s_ds_line) - s_ds_tail);
            s_play_bytes += (uint32_t)n;
            s_ds_tail += n;
            if (qw_play_muted()) {
                s_ds_tail = 0;
            } else if (s_ds_tail >= AUDIO_BLK) {
                size_t w = s_ds_tail - (s_ds_tail % AUDIO_BLK);
                if (bsp_audio_write(s_ds_line, w) != ESP_OK)
                    ESP_LOGW("stream", "audio write fail %u B", (unsigned)w);
                memmove(s_ds_line, s_ds_line + w, s_ds_tail - w);
                s_ds_tail -= w;
            }
        } else if (st == DS_REC) {
            if (bsp_audio_read(mic, AUDIO_CHUNK * 2) == ESP_OK) ds_feed_mic(mic, AUDIO_CHUNK * 2);
        } else if (st == DS_PLAY) {
            // item76 五轮:fade 隔离垫静音边界。欠载前对尾部 30ms 淡出,恢复时头部 30ms 淡入;
            // 只在 PCM 样本域做,ring 记账不动。
            enum { FADE_N = 720 };                    // 30ms @24k
            static bool s_was_starved;
            static int64_t s_last_i2s_us;
            static unsigned s_i2s_gap;
            size_t n = ds_play_drain(s_ds_line + s_ds_tail, sizeof(s_ds_line) - s_ds_tail);
            s_play_bytes += (uint32_t)n;                  // 已播字节:台词卡翻页节奏按它折算
            if (n >= 2) {
                int16_t *pcmw = (int16_t *)(s_ds_line + s_ds_tail);
                size_t ns = n / 2;
                size_t fh = ns < FADE_N ? ns : FADE_N;
                if (s_was_starved) {
                    for (size_t i = 0; i < fh; i++)
                        pcmw[i] = (int16_t)(((int32_t)pcmw[i] * (int32_t)i) / (int32_t)fh);
                    s_was_starved = false;
                }
                if (ds_play_drain_starved()) {
                    size_t ft = ns < FADE_N ? ns : FADE_N;
                    for (size_t i = 0; i < ft; i++)
                        pcmw[ns - 1 - i] = (int16_t)(((int32_t)pcmw[ns - 1 - i] * (int32_t)i) / (int32_t)ft);
                    s_was_starved = true;
                }
            }
            s_ds_tail += n;
            if (!n) {
                // item76:MiMo 分片间隙/预缓冲期间别让 I2S DMA 干跑。用 20ms 数字静音垫住;
                // 有残块则补零成一整块冲出,保持 DMA 对齐,防爆音/杂音。
                if (s_ds_tail < AUDIO_BLK) {
                    memset(s_ds_line + s_ds_tail, 0, AUDIO_BLK - s_ds_tail);
                    if (bsp_audio_write(s_ds_line, AUDIO_BLK) != ESP_OK)
                        ESP_LOGW("stream", "audio silence write fail");
                    s_ds_tail = 0;
                    s_was_starved = true;
                }
                static unsigned s_ds_starve;
                if ((++s_ds_starve % 25u) == 1u)   // 约 0.5s 一行,证明这是欠载垫音而非播放内容
                    ESP_LOGW("stream", "ds play starvation: silence pad free=%u",
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
            } else if (s_ds_tail >= AUDIO_BLK) {
                size_t w = s_ds_tail - (s_ds_tail % AUDIO_BLK);   // 只写整 DMA 块
                // 仪表(第 3 条):切率失败后 codec 休眠,write 返回 INVALID_STATE 会静默丢音,必须留痕
                int64_t t0 = esp_timer_get_time();
                if (s_last_i2s_us && t0 - s_last_i2s_us > 12000) {   // >12ms 空窗=DMA 可能已饿
                    if ((++s_i2s_gap % 50u) == 1u)
                        ESP_LOGW("stream", "i2s feed gap %dms n=%u", (int)((t0 - s_last_i2s_us) / 1000),
                                 (unsigned)s_ds_tail);
                }
                if (bsp_audio_write(s_ds_line, w) != ESP_OK)
                    ESP_LOGW("stream", "audio write fail %u B", (unsigned)w);
                s_last_i2s_us = esp_timer_get_time();
                memmove(s_ds_line, s_ds_line + w, s_ds_tail - w);
                s_ds_tail -= w;
            }
        } else {
            s_ds_tail = 0;
            s_play_bytes = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(qw_on ? 1 : (xz_on ? (xz_did_io ? 1 : 10) : 20)));
    }
    esp_task_wdt_delete(NULL);
    free(mic);
    ESP_LOGI("stream", "audio 任务结束");
    audio_task_exit();
}

static void audio_start(void) {
    if (s_audio_task || s_audio_run) return;   // s_audio_run 在任务退出才置 false,挡住旧任务未删又建
    s_audio_run = true;
    xTaskCreate(audio_task, "audio_rt", 6144, NULL, 6, &s_audio_task);
}
static void audio_stop(void) {
    s_audio_run = false;
    // 等任务真退出(自删时会清 s_audio_task),避免旧任务和新任务并发抢 I2S
    for (int i = 0; i < 50 && s_audio_task; i++) vTaskDelay(pdMS_TO_TICKS(10));
}

void demo_stream_exit(void) {
    s_run = false;
    if (s_page_on) ds_page_exit();        // 全页浏览在身则收掉(释放文档)
    ds_turn_abort();                   // DS 轮次在途则中止收尾
    qw_close();                         // qwen 会话在途同收(2026-11-25)
    xz_close();                         // v1.9-new:小智会话同收
    audio_stop();                       // 音频常开,退出页时停
    vTaskDelay(pdMS_TO_TICKS(100));   // 等 stream_task 退出
    g_lcd_flush_skip = false;               // 离开直写页:LVGL 恢复 ownership(须在退页复位后再清)
    if (s_scr) { lv_obj_delete(s_scr); s_scr = NULL; }
}

// 推流暂停钩子:对话激活时停收/刷,腾 WiFi/CPU。存根待接音频后启用。
void stream_set_paused(bool p) { demo_playback_pause(p); }  // r29 回退 r28:语音期重新暂停播片
static inline bool stream_paused(void) { return false; }

// DeepSeek 上云期堆腾挪:让渡气泡画布(13.2KB,轮毕按需重建)。
// 实测上云期仅余 11.6KB → TLS 卡死(2026-11-23 串口档)。
bool demo_stream_ds_heap(bool release) {
    demo_playback_msg_trim(release);
    ESP_LOGI("stream", "ds heap %s free=%u maxblk=%u", release ? "release" : "reclaim",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return true;
}

// ── 全屏文字页(2026-11-23 开发者裁:页在身停播;天机定法 LVGL 接管,原生滚动条) ──
static lv_obj_t *s_page_scr;             // 页容器(可滚)
static lv_obj_t *s_page_prev;            // 进页前的屏,退页原样回
static lv_obj_t *s_page_cont;            // 页内可滚容器
static lv_obj_t *s_page_lab;             // 正文标签
static char *s_page_doc;                 // 会话史文本(进页入堆,退页释放)
static int s_page_lines;

static void ds_page_build(const char *doc) {
    extern const lv_font_t yumenBold17;
    s_page_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_page_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_page_scr, lv_color_hex(0x16100D), 0);   // 护木墙板深褐:容器已透明,底色须落在屏上
    lv_obj_set_style_bg_opa(s_page_scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_page_scr, 0, 0);
    // 竖板缝(规范第 7 节):缝画在屏幕层,容器底透明,故缝在文字之下、不随内容滚动
    for (int x = 14; x < 236; x += 34) {
        lv_obj_t *seam = lv_obj_create(s_page_scr);
        lv_obj_remove_flag(seam, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(seam, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_pos(seam, x, 4);
        lv_obj_set_size(seam, 1, 312);
        lv_obj_set_style_bg_color(seam, lv_color_hex(0x1F1611), 0);   // 板缝
        lv_obj_set_style_border_width(seam, 0, 0);
        lv_obj_set_style_radius(seam, 0, 0);
        lv_obj_set_style_pad_all(seam, 0, 0);
    }
    lv_obj_t *cont = lv_obj_create(s_page_scr);        // 规范第 7 节:容器 4,4 · 232×312 R6
    lv_obj_set_pos(cont, 4, 4);
    lv_obj_set_size(cont, 232, 312);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0x16100D), 0);   // 护木墙板深褐
    lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);              // 透明:让屏层板缝透出
    lv_obj_set_style_radius(cont, 6, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 6, 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_width(cont, 3, LV_PART_SCROLLBAR);          // 3px 贴右缘(x=231)
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xC9A227), LV_PART_SCROLLBAR);       // 滑块黄铜
    lv_obj_set_style_bg_color(cont, lv_color_hex(0x251B14), LV_PART_SCROLLBAR | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(cont, 2, LV_PART_SCROLLBAR);
    s_page_lab = lv_label_create(cont);
    lv_label_set_recolor(s_page_lab, true);      // 认行内色标:主人 #7EB6FF / agent 默认白(开发者 2026-11-23:勿用「爵/鱼」字样)
    lv_obj_set_style_text_font(s_page_lab, &yumenBold17, 0);
    lv_obj_set_style_text_color(s_page_lab, lv_color_hex(0xEDE6DA), 0);   // Agent 象牙白(规范第 7 节)
    lv_obj_set_style_text_line_space(s_page_lab, -15, 0);         // 17px 字模 line_height 33,压到 18
    lv_label_set_long_mode(s_page_lab, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_page_lab, 214);                           // 12 字/行(214÷17=12.58)
    lv_label_set_text_static(s_page_lab, doc);
    lv_obj_update_layout(cont);
    lv_obj_scroll_to_y(cont, lv_obj_get_scroll_bottom(cont), LV_ANIM_OFF);   // 初始落到最新末行;UP 仍向旧,DOWN 仍向新
    s_page_cont = cont;
}

static void ds_page_enter(void) {
    if (s_page_on) return;
    s_page_doc = malloc(6144);          // 2026-11-24:4KB 装不下 20 条满史(单条上限已扩到 1KB)
    const char *doc;
    if (!s_page_doc) {
        doc = "文字页内存不足";
    } else {
        int dn = ds_hist_doc(s_page_doc, 6144);
        doc = (dn == -2) ? "文字页内存不足"
              : (dn >= 0 && s_page_doc[0]) ? s_page_doc : "会话还没有内容。";
    }
    s_page_lines = 1;
    for (const char *p = doc; *p; p++) if (*p == '\n') s_page_lines++;
    if (!bsp_lvgl_lock(500)) {                   // 2026-11-24:此处原为静默返回,今晚一桩
        ESP_LOGW("stream", "page enter: lvgl lock timeout, drop");   // 「按了没反应」被它藏了一整轮
        free(s_page_doc); s_page_doc = NULL; return; }
    s_page_prev = lv_screen_active();
    demo_playback_page(true);        // 停立绘让纸;同一 LVGL 锁内交出 flush ownership
    ds_page_build(doc);
    lv_screen_load(s_page_scr);
    lv_obj_invalidate(s_page_scr);    // 强制全屏重画
    s_page_on = true;
    bsp_lvgl_unlock();
    ESP_LOGI("stream", "page enter lines=%d", s_page_lines);
}

static void ds_page_exit(void) {
    if (!s_page_on) return;
    if (!bsp_lvgl_lock(500)) {
        ESP_LOGW("stream", "page exit: lvgl lock timeout");
        return;
    }
    if (s_page_prev) lv_screen_load(s_page_prev);   // 先切走,再删旧 active screen
    if (s_page_scr) lv_obj_delete(s_page_scr);
    s_page_scr = NULL; s_page_cont = NULL; s_page_lab = NULL; s_page_prev = NULL;
    demo_playback_page(false);       // 退页:底图重贴、续播;同一锁内收回直写 ownership
    bsp_lvgl_unlock();
    s_page_on = false;
    demo_playback_restore();         // 立即整屏重贴,免残页留在屏上
    free(s_page_doc); s_page_doc = NULL;
}

// 起录失败原因细分(2026-12-01 设计决定):wifi/key/忙/内存分开报,不再一律「内存不足」。
// 卡上红字(kind=3)只在无轮次时写:s_msg 在轮次在途是用户原话/答话,覆写即吃字;
// 忙态只走 kind=0 状态行,卡面继续显示「识别中/思考中」本身就是她在忙的明证。
static void rec_fail_notify(const char *why, bool in_turn) {
    demo_stream_ds_notify(0, why);
    if (!in_turn) demo_stream_ds_notify(3, why);
}

// v1.1.4 开机联网提示时机(设计决定):开机 30s 内且从未连上=还在连,给「正在联网」;
// 连上过又掉线、或超 30s 仍无=真没联网,才指路去配 WiFi。
static const char *wifi_fail_text(void) {
    return (!s_wifi_ever && esp_timer_get_time() < 30000000LL)
         ? "正在联网,稍等几秒" : "没联网,按齿轮进设定页配WiFi";
}

// DeepSeek 轮次(开发者 2026-11-19 案)占 OK 短按:开录/停录上云;
// MOSS realtime 原路保留,改走 OK 长按。
void demo_stream_key(bsp_btn_t btn, bsp_btn_ev_t ev) {
    ds_news_activity();                     // 定时播报:任何按键都算用户活动(含被吞的唤醒键)
    if (demo_playback_wake((int)btn) || demo_playback_key_swallow((int)btn, (int)ev)) return;  // 屏保唤醒:只吞这一次按键
    // 仅真屏保(无待切态)才吞键;切态中已唤醒,放行,免得「唤醒后马上按 mic 没反应」
    if (demo_playback_mode() == 0 && demo_playback_pending() < 0) return;
    demo_playback_touch();
    ESP_LOGI("stream", "key btn=%d ev=%d sel=%d ds=%d",
             (int)btn, (int)ev, s_icon_sel, (int)ds_state());

    // ── 全局长按 OK:先退掉当前页面,再直接起录(开发者 2026-11-29 令)──
    if (btn == BSP_BTN_OK && ev == BSP_BTN_LONG) {
        if (s_page_hold) { s_page_hold = 0; ESP_LOGI("stream", "page hold abort by OK long"); }   // v1.4:翻页中按 OK 立即起录并清翻页
        if (prov_active()) prov_exit();
        else if (s_page_on) ds_page_exit();
        s_icon_sel = UI_FOC_CARD;
        int free_before = (int)heap_caps_get_free_size(MALLOC_CAP_8BIT);
        bool rec = false;
        const char *why = NULL;
        bool in_turn = false;
        if (!s_wifi_ok) {
            why = wifi_fail_text();
        } else if (voice_ready() || voice_busy()) {
            // v1.9-new PTT(2026-12-09):xz/qw 同款按住说话,播报期按下=打断即录
            if (!voice_busy() && ds_state() == DS_IDLE) {
                if (v_xz()) xz_hold(true); else qw_open();
            }
            const qw_state_t qs = voice_state();
            if (qs == QW_CONNECTING || qs == QW_ACTIVE) { voice_hold(true); rec = true; }
            else if (qs == QW_CLOSING) why = "连接还在收尾,两秒后再按";
            else if (ds_state() != DS_IDLE) { why = "上一句还没说完,稍等"; in_turn = true; }
            else why = "连接没起来,稍后再按";   // xz/qw_open 自身已按真实原因上卡,此处兜底不猜内存
        } else if (!ds_ready()) {
            why = "没填key,进设定页填了才能聊";
        } else {
            if (ds_state() == DS_PLAY) { ds_turn_abort(); s_asr_got = false; }
            else if (ds_state() == DS_IDLE) s_asr_got = false;
            ds_turn_start();
            rec = (ds_state() == DS_REC);       // 起录失败(堆不足)时不得锁键,否则短按全被吞
            if (!rec) {
                if (ds_state() != DS_IDLE) { why = "她正想着呢,说完再按"; in_turn = true; }
                // IDLE 时 ds_turn_start 已按真实原因上卡(没key/忙),不再误报内存不足
            }
        }
        s_mic_held = rec; s_icon_pressed = rec;
        ui_refresh_status();
        ESP_LOGI("stream", "global long-OK rec=%d free=%d why=%s",
                 (int)rec, free_before, why ? why : "-");
        if (why) rec_fail_notify(why, in_turn);
        return;
    }

    if (prov_active()) {                    // 配网页在身:OK 单击退回,余键不理
        if (btn == BSP_BTN_OK && ev == BSP_BTN_CLICK) prov_exit();
        return;
    }
    if (s_page_on) {                        // 全屏文字页:UP/DOWN 滚动,OK 退回待机
        if (btn == BSP_BTN_UP && s_page_cont && bsp_lvgl_lock(100)) {
            lv_obj_scroll_by(s_page_cont, 0, 36, LV_ANIM_OFF); bsp_lvgl_unlock();    // 内容下移=看早的行
        }
        else if (btn == BSP_BTN_DOWN && s_page_cont && bsp_lvgl_lock(100)) {
            lv_obj_scroll_by(s_page_cont, 0, -36, LV_ANIM_OFF); bsp_lvgl_unlock();   // 内容上移=看晚的行
        }
        else if (btn == BSP_BTN_OK && ev == BSP_BTN_CLICK) ds_page_exit();   // 只认 CLICK:PRESS 退了,同次 CLICK 会重进
        return;
    }
    if (ev == BSP_BTN_LONG) {
        // v1.4 长按 UP/DOWN 连翻:LONG 启动(300ms 已按住),RELEASE 停;翻页中按 OK 清状态。
        // 放 s_mic_held 检查之前会让录音中也能连翻,故仅在非 mic-held 时处理(下方 s_mic_held 块先吞)。
        if ((btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) && !s_mic_held) {
            s_page_hold = (btn == BSP_BTN_UP) ? 1 : 2;
            s_page_next_us = esp_timer_get_time() + PAGE_HOLD_FIRST_US;
            s_page_manual = true;
            ESP_LOGI("stream", "page hold start dir=%d", s_page_hold);
        }
        return;                             // 其余长按无功能(开发者 2026-11-23:mic 无挂断,非 realtime)
    }
    if (s_mic_held) {                       // 按住说话期间:只认 mic 松手,余键不理(设计决定)
        if (btn == BSP_BTN_OK && ev == BSP_BTN_RELEASE) {
            s_mic_held = false; s_icon_pressed = false;
            voice_hold(false);              // 2026-12-09:voice PTT 松手提交/弃发(xz 必需;原漏接,qw 长按下全靠此修复)
            if (ds_state() == DS_REC) ds_turn_stop();
        }
        return;
    }
    // v1.4 长按 UP/DOWN 松手:停连翻(长按不产生 CLICK,故 RELEASE 是唯一收尾)
    if ((btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) && ev == BSP_BTN_RELEASE && s_page_hold) {
        ESP_LOGI("stream", "page hold stop dir=%d", s_page_hold);
        s_page_hold = 0;
        s_page_next_us = 0;
        return;
    }
    // 翻页中按 OK(PRESS 或 LONG):立即清翻页状态,后续走正常 OK 起录流程
    if (btn == BSP_BTN_OK && (ev == BSP_BTN_PRESS || ev == BSP_BTN_LONG) && s_page_hold) {
        s_page_hold = 0;
        s_page_next_us = 0;
        ESP_LOGI("stream", "page hold abort by OK");
    }
    if ((btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) && ev == BSP_BTN_CLICK && voice_ptt_busy()) return;
    if (btn == BSP_BTN_UP   && ev == BSP_BTN_CLICK) { s_icon_sel = icon_rot(s_icon_sel, -1); return; }
    if (btn == BSP_BTN_DOWN && ev == BSP_BTN_CLICK) { s_icon_sel = icon_rot(s_icon_sel, +1); return; }
    if (btn != BSP_BTN_OK) return;
    switch (s_icon_sel) {
    case UI_FOC_VOLM:                       // ①音量−:OK 单击 -10
        if (ev == BSP_BTN_CLICK) { s_volume = (s_volume <= 0) ? 0 : s_volume - 10; bsp_audio_set_volume((uint8_t)s_volume); demo_playback_vol_overlay(s_volume); vol_save_defer(); }
        break;
    case UI_FOC_VOLP:                       // ②音量+:OK 单击 +10
        if (ev == BSP_BTN_CLICK) { s_volume = (s_volume >= 100) ? 100 : s_volume + 10; bsp_audio_set_volume((uint8_t)s_volume); demo_playback_vol_overlay(s_volume); vol_save_defer(); }
        break;
    case UI_FOC_CARD:                       // ③台词卡/Mic:qwen/xz 按压开连/按住说话;无配置走 DS
        if (voice_ready() || voice_busy()) {
            if (v_xz()) {                      // v1.9-new PTT:小智按住说话/松手发送,与 qw 同语义
                if (ev == BSP_BTN_PRESS)   { xz_hold(true);  s_icon_pressed = true; }
                if (ev == BSP_BTN_RELEASE) { xz_hold(false); s_icon_pressed = false; }
                break;
            }
            if (ev == BSP_BTN_PRESS) {
                if (!voice_busy()) {
                    if (ds_state() == DS_IDLE) qw_open();   // DS 在轮次中则不理(互斥)
                    else demo_stream_ds_notify(0, "上一句还没说完,稍等");
                }
                const qw_state_t qs = voice_state();
                if (qs == QW_CONNECTING || qs == QW_ACTIVE) {
                    qw_hold(true);
                    s_icon_pressed = true;
                } else if (qs == QW_CLOSING && s_msg_from != 2) {
                    demo_stream_ds_notify(3, "连接还在收尾,两秒后再按");
                }
            } else if (ev == BSP_BTN_RELEASE) {
                qw_hold(false);
                s_icon_pressed = false;
            }
            break;
        }
        if (ev == BSP_BTN_PRESS) {
            s_icon_pressed = true;
            // 开发者 2026-11-24:只听 TTS 时打断(PLAY),请求思考中(THINK)不可掐——
            // 掐了本轮 ASR 白做、chat 都不发,用户看到的就是「第二轮没反应」。THINK 由 ds_turn_start 提示稍等。
            // s_asr_got 亦只在真要起录时清:THINK 清它会让屏上先闪「识别中」再跳「请稍等」。
            if (ds_state() == DS_PLAY) { ds_turn_abort(); s_asr_got = false; }
            else if (ds_state() == DS_IDLE) s_asr_got = false;
            // 起录失败原因细分(2026-12-01):先中断旧播报(上面已做),再按真实原因提示
            if (!s_wifi_ok) {
                rec_fail_notify(wifi_fail_text(), false);
            } else if (!ds_ready()) {
                rec_fail_notify("没填key,进设定页填了才能聊", false);
            } else {
                ds_turn_start();
                s_mic_held = (ds_state() == DS_REC);            // 真起录才锁键
            }
        }
        if (ev == BSP_BTN_RELEASE) {
            s_icon_pressed = false; s_mic_held = false;
            if (ds_state() == DS_REC) ds_turn_stop();
        }
        break;
    case UI_FOC_CHEV:                       // ④展开:进全屏文字页(唯一入口)
        if (ev == BSP_BTN_CLICK) ds_page_enter();
        break;
    case UI_FOC_GEAR:                       // ⑤齿轮:配网(Wi-Fi + DeepSeek key)
        if (ev == BSP_BTN_CLICK) {
            prov_start();
            if (!prov_active())            // r40:20s 等待后 abort 不能没反馈
                rec_fail_notify("内存不足或被占用,配网页暂不可用", false);
        }
        break;
    case UI_FOC_NEWS:                       // item99:报纸=定时搭话开关,切 NVS "news",与配网页同源
        if (ev == BSP_BTN_CLICK) {
            s_news_on = !prov_news_on();
            prov_news_set(s_news_on);
            demo_stream_ds_notify(2, s_news_on ? "搭话已开" : "搭话已关");
            ESP_LOGI("stream", "news toggle -> %d", (int)s_news_on);
        }
        break;
    }
}
