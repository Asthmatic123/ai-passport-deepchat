// main/stream_video.c —— 320x240 满屏推流:TCP:8080 收条带 zlib 帧,
// tinfl(ROM) 解压 RGB332 索引 → 固定 256 色表展开 RGB565 → SPI 逐条带上屏。
// 几何:ST7789P3 物理 240x320 竖屏原生,不旋转——内容正立(2026-11-28 爵爷案)。
// 内存:压缩条带缓冲 6KB + 解压行缓冲 3840B + RGB565 展开 7680B,合计 <18KB,无整帧。
// 帧格式(w=320,h=240):
//   [u8 nstripes] 此后 nstripes 次: [u16le len][len B zlib 数据]
//   len=0 → 该 12 行条带未变,跳过不重绘; len>0 → inflate 3840B 逐条带上屏。
//   条带 i 覆盖逻辑行 [i*12, i*12+12),宽 320。一帧 20 条带。
#include "stream_video.h"
#include "demo.h"
#include "bsp_display.h"
#include "esp_lcd_panel_ops.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "miniz.h"
#include <string.h>
#include <errno.h>

#define SV_PORT      8080
#define SV_W         240
#define SV_H         320
#define SV_STRIPES   20              // 240/12
#define SV_SROWS     16
#define SV_SBYTES    (SV_W * SV_SROWS)      // 3840B RGB332/条带
#define SV_CMP_MAX   6144            // 压缩条带上限( zlib 最坏略胀,3840 源 6K 足够)
#define SV_RX_CAP    4096            // 收流缓冲上限(原静态 s_rx[] 改为按需堆分配)

static volatile bool s_on;           // 守护监听在跑(WiFi通后常驻)
static volatile bool s_active;       // 真正 PC 接入且正在推流抢占(显示归推流)
static volatile bool s_run;          // 任务存活旗
static TaskHandle_t s_task;
static volatile int s_fps, s_frames, s_bad;
static volatile int64_t s_disc_us;
static bool bufs_alloc(void);        // 按需分配(PC 连上才占)
static void bufs_free(void);   // 断流时刻;10s 宽限内重连不闪回板载模式
#define SV_GRACE_US (10LL * 1000 * 1000)
static volatile bool s_wifi_up;
static void (*s_on_release)(void);    // PC 断开回调:上层重贴原模式
void stream_video_set_release_cb(void (*cb)(void)) { s_on_release = cb; }

// 缓冲(进入时分配,退出释放)
static uint8_t *s_cmp;               // SV_CMP_MAX 压缩条带
static uint8_t *s_rgb332;            // SV_SBYTES 解压出的条带索引
static uint16_t *s_line16;           // SV_W*SV_SROWS RGB565 展开 = 7680B

// RGB332 固定网格 256 色表(编译期常量,免色表帧);s_pal332 随 bufs_alloc 分配
static uint16_t *s_pal332;
static bool s_pal_ready;
static void pal332_init(void) {
    if (s_pal_ready) return;
    for (int i = 0; i < 256; i++) {
        // r3g3b2 网格还原 8bit 再压 RGB565;位复写近似全幅
        int r = (i >> 5) & 7, g = (i >> 2) & 7, b = i & 3;
        int r8 = (r << 5) | (r << 2) | (r >> 1);   // 3bit→8bit 复写
        int g8 = (g << 5) | (g << 2) | (g >> 1);
        int b8 = (b << 6) | (b << 4) | (b << 2) | b;  // 2bit→8bit 复写
        s_pal332[i] = (uint16_t)(((r8 & 0xF8) << 8) | ((g8 & 0xFC) << 3) | (b8 >> 3));
    }
    s_pal_ready = true;
}

// ── 收流:整块读再切,与旧 tcp_fill/read_src 同法 ──
static int s_sock = -1;
static uint8_t *s_rx;              // SV_RX_CAP,bufs_alloc 后有效
static size_t s_rxlen, s_rxpos;
static int tcp_fill(int timeout_ms) {
    if (!s_sock || !s_rx) return 0;
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    setsockopt(s_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int r = recv(s_sock, s_rx, SV_RX_CAP, 0);
    if (r == 0) return 0;                 // 对端真关闭
    if (r < 0) {
        // SO_RCVTIMEO 到点 recv 返 -1/EAGAIN:这是"本轮无数据",不是断链
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        return -1;                         // 其余才是真错误
    }
    s_rxlen = (size_t)r; s_rxpos = 0;
    return r;
}
static int read_src(void *buf, size_t len, int timeout_ms) {
    if (!s_rx) return -1;
    uint8_t *o = buf;
    size_t got = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (got < len) {
        esp_task_wdt_reset();              // 收流深循环:持续喂狗防误杀(连接僵死由帧看门狗断链)
        if (s_rxpos < s_rxlen) {
            size_t avail = s_rxlen - s_rxpos, want = len - got;
            size_t take = avail < want ? avail : want;
            memcpy(o + got, s_rx + s_rxpos, take);
            s_rxpos += take; got += take;
            continue;
        }
        int left = (int)((deadline - esp_timer_get_time()) / 1000);
        if (left <= 0) break;
        int r = tcp_fill(left);
        if (r < 0) return -1;              // 真断链才冒 -1
        // r == 0:本轮无数据,继续等,直到 deadline
    }
    return (int)got;
}

static int tcp_accept(void) {
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0) return -1;
    int one = 1; setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(SV_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) || listen(l, 1)) { close(l); return -1; }
    struct timeval tv = { .tv_sec = 2 };     // accept 2s 一轮:短于 5s 狗限,主循环能喂狗
    setsockopt(l, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ESP_LOGI("svideo", "tcp :%d listen", SV_PORT);
    int s = accept(l, NULL, NULL);
    close(l);
    if (s >= 0) {
        s_rxpos = s_rxlen = 0;
        int one = 1, rcv = 16384;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
        ESP_LOGI("svideo", "tcp client in");
    }
    return s;
}

// 解一条带并上屏。buf=压缩数据,len=压缩长,y0=逻辑行起
// tinfl_decompressor 结构体约 11KB(Huffman 表)——bufs_alloc 按需堆分配,勿上栈(栈炸实证 2026-11-28)
static tinfl_decompressor *s_inflator;
static bool draw_stripe(esp_lcd_panel_handle_t panel, const uint8_t *cbuf, size_t clen, int y0) {
    if (!s_inflator || !s_rgb332 || !s_line16 || !s_pal332) return false;
    tinfl_init(s_inflator);
    size_t in_n = clen, out_n = SV_SBYTES;
    tinfl_status st = tinfl_decompress(s_inflator, cbuf, &in_n,
                                       s_rgb332, s_rgb332, &out_n,
                                       TINFL_FLAG_PARSE_ZLIB_HEADER |
                                       TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    size_t got = out_n;
    if (st != TINFL_STATUS_DONE || got != SV_SBYTES) { s_bad++; return false; }
    // 12 行逐行展开 RGB565(放 s_line16 一帧条带 = 320*12 像素),一次 draw_bitmap
    for (int r = 0; r < SV_SROWS; r++) {
        const uint8_t *src = s_rgb332 + r * SV_W;
        uint16_t *dst = s_line16 + r * SV_W;
        for (int x = 0; x < SV_W; x++) dst[x] = __builtin_bswap16(s_pal332[src[x]]);
    }
    bool locked = bsp_lvgl_lock(200);
    esp_lcd_panel_draw_bitmap(panel, 0, y0, SV_W, y0 + SV_SROWS, s_line16);
    if (locked) bsp_lvgl_unlock();
    return true;
}

static void svideo_task(void *arg) {
    (void)arg;
    esp_lcd_panel_handle_t panel = bsp_display_panel();
    esp_task_wdt_add(NULL);
    int64_t t0 = esp_timer_get_time();
    int fc = 0;
    // 竖屏原生 240x320:不旋转,内容正立。
    // 抢占式(2026-11-28):不在进入时清屏(会抹掉原模式);等 PC 接入再清一次并接管显示。
    while (s_run) {
        esp_task_wdt_reset();
        if (!s_wifi_up) { vTaskDelay(pdMS_TO_TICKS(200)); continue; }
        if (s_sock < 0) {
            s_sock = tcp_accept();          // accept 自身阻塞 2s,不必再 delay
            if (s_sock >= 0 && !bufs_alloc()) {   // PC 真连上才占缓冲
                close(s_sock); s_sock = -1; vTaskDelay(pdMS_TO_TICKS(500)); continue;
            }
            if (s_sock < 0) {
                // 断流宽限:10s 内无重连才交还显示,避免 PC 抖动时闪回板载播片
                if (s_active && s_disc_us && esp_timer_get_time() - s_disc_us > SV_GRACE_US) {
                    s_active = false; s_disc_us = 0;
                    bufs_free();          // 断开即还缓冲,空闲堆回到无推流水平
                    ESP_LOGI("svideo", "PC gone 10s -> release display/bufs, resume playback");
                    if (s_on_release) s_on_release();
                }
                continue;
            }
            // PC 接入:先置 active 让 playback tick 停画,让出一帧避免 SPI 撞车
            s_active = true;
            vTaskDelay(pdMS_TO_TICKS(60));
            bool lk = bsp_lvgl_lock(300);
            memset(s_line16, 0, SV_W * SV_SROWS * 2);
            for (int y = 0; y < SV_H; y += SV_SROWS)
                esp_lcd_panel_draw_bitmap(panel, 0, y, SV_W, y + SV_SROWS, s_line16);
            if (lk) bsp_lvgl_unlock();
            s_frames = s_bad = s_fps = 0;
            s_disc_us = 0;
            ESP_LOGI("svideo", "PC connected -> preempt display, playback halted");
        }
        // 帧解析
        uint8_t b;
        int fr0 = read_src(&b, 1, 2000);
        if (fr0 < 0) {
            shutdown(s_sock, SHUT_RDWR); close(s_sock); s_sock = -1;
            // 保持 s_active:屏幕停在最后一帧,板载播片继续停,等 10s 宽限到点
            if (s_active) { s_disc_us = esp_timer_get_time();
                ESP_LOGI("svideo", "PC disconnected -> hold last frame 10s"); }
            continue;
        }
        if (fr0 == 0) continue;
        if (b != 0xA5) continue;
        if (read_src(&b, 1, 2000) != 1 || b != 0x5A) { s_bad++; continue; }
        uint8_t wh[4]; size_t n = 0;
        while (n < 4) {
            int g = read_src(wh + n, 4 - n, 500);
            if (g <= 0) break;
            n += g;
        }
        if (n < 4) { s_bad++; continue; }
        int w = wh[0] | (wh[1] << 8), h = wh[2] | (wh[3] << 8);
        if (w == SV_W && h == SV_H) {          // 条带 zlib 帧
            uint8_t ns = 0;
            if (read_src(&ns, 1, 2000) != 1) { s_bad++; continue; }
            if (ns == 0 || ns > SV_STRIPES) { s_bad++; continue; }
            bool ok = true;
            for (int i = 0; ok && i < ns; i++) {
                uint8_t lb[2]; size_t m = 0;
                while (m < 2) { int g = read_src(lb + m, 2 - m, 2000); if (g <= 0) { ok = false; break; } m += g; }
                if (!ok) break;
                int len = lb[0] | (lb[1] << 8);
                if (len == 0) continue;                    // 未变条带跳过
                if (len > SV_CMP_MAX) { ok = false; s_bad++; break; }
                m = 0;
                while (m < (size_t)len) { int g = read_src(s_cmp + m, len - m, 2000); if (g <= 0) { ok = false; break; } m += g; }
                if (!ok) break;
                if (!draw_stripe(panel, s_cmp, len, i * SV_SROWS)) { ok = false; break; }
            }
            if (ok) {
                s_frames++; fc++;
                int64_t el = esp_timer_get_time() - t0;
                if (el > 2000000) {
                    s_fps = fc * 1000000 / el; fc = 0; t0 = esp_timer_get_time();
                    ESP_LOGI("svideo", "fps=%d frames=%d bad=%d free=%u maxblk=%u",
                             s_fps, s_frames, s_bad,
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
                }
            }
            continue;
        }
        if (w == 0 && h == 256) {              // 色表帧:兼旧,读掉(固定 RGB332 网格不用)
            uint8_t pb[768]; size_t m = 0;
            while (m < sizeof(pb)) { int g = read_src(pb + m, sizeof(pb) - m, 2000); if (g <= 0) break; m += g; }
            continue;
        }
        s_bad++;                               // 未知帧型:流错位,断链重同步
        ESP_LOGW("svideo", "drop frame w=%d h=%d", w, h);
    }
    if (s_sock >= 0) { close(s_sock); s_sock = -1; }
    esp_task_wdt_delete(NULL);
    s_task = NULL;
    vTaskDelete(NULL);
}

// 外部供 wifi 状态(复用 demo_stream 的 STA):由调用侧告知 IP 到手
void stream_video_wifi_up(bool up) { s_wifi_up = up; }

// 按需分配:只有 PC 真连上才占这 ~17.6KB,断开即还(爵爷 2026-11-29 定)
static bool bufs_alloc(void) {
    if (s_cmp) return true;
    s_cmp = heap_caps_malloc(SV_CMP_MAX, MALLOC_CAP_8BIT);
    s_rgb332 = heap_caps_malloc(SV_SBYTES, MALLOC_CAP_8BIT);
    s_line16 = heap_caps_malloc(SV_W * SV_SROWS * 2, MALLOC_CAP_8BIT);
    s_inflator = heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_8BIT);
    s_rx = heap_caps_malloc(SV_RX_CAP, MALLOC_CAP_8BIT);
    s_pal332 = heap_caps_malloc(256 * sizeof(uint16_t), MALLOC_CAP_8BIT);
    if (!s_cmp || !s_rgb332 || !s_line16 || !s_inflator || !s_rx || !s_pal332) {
        ESP_LOGW("svideo", "bufs alloc fail free=%u maxblk=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        if (s_cmp) { heap_caps_free(s_cmp); s_cmp = NULL; }
        if (s_rgb332) { heap_caps_free(s_rgb332); s_rgb332 = NULL; }
        if (s_line16) { heap_caps_free(s_line16); s_line16 = NULL; }
        if (s_inflator) { heap_caps_free(s_inflator); s_inflator = NULL; }
        if (s_rx) { heap_caps_free(s_rx); s_rx = NULL; }
        if (s_pal332) { heap_caps_free(s_pal332); s_pal332 = NULL; }
        s_pal_ready = false;
        return false;
    }
    pal332_init();
    ESP_LOGI("svideo", "bufs alloc ok free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    return true;
}

static void bufs_free(void) {
    if (s_cmp) { heap_caps_free(s_cmp); s_cmp = NULL; }
    if (s_rgb332) { heap_caps_free(s_rgb332); s_rgb332 = NULL; }
    if (s_line16) { heap_caps_free(s_line16); s_line16 = NULL; }
    if (s_inflator) { heap_caps_free(s_inflator); s_inflator = NULL; }
    if (s_rx) { heap_caps_free(s_rx); s_rx = NULL; }
    if (s_pal332) { heap_caps_free(s_pal332); s_pal332 = NULL; }
    s_pal_ready = false;
}

bool stream_video_enter(void) {
    if (s_on) return true;
    s_frames = s_bad = s_fps = 0;
    s_sock = -1;
    s_rxpos = s_rxlen = 0;
    s_run = true;
    if (xTaskCreate(svideo_task, "svideo", 8192, NULL, 6, &s_task) != pdPASS) {
        s_run = false;
        return false;
    }
    s_on = true;
    return true;
}

void stream_video_exit(void) {
    if (!s_on) return;
    if (s_active) { s_active = false; if (s_on_release) s_on_release(); }
    s_run = false;
    for (int i = 0; i < 80 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(20));
    bufs_free();
    s_on = false;
}

bool stream_video_active(void) { return s_active; }
int  stream_video_fps(void)    { return s_fps; }
int  stream_video_frames(void) { return s_frames; }
int  stream_video_bad(void)    { return s_bad; }
