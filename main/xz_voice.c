// main/xz_voice.c —— 小智(xiaozhi)云语音通路(v1.9-new)。
// 协议参照 arraylee/ai-passport-xiaozhi-custom(仅连接/数据面,功能面按维护者令裁剪):
//   1) POST https://api.tenclass.net/xiaozhi/ota/ (Activation-Version:1, Device-Id=MAC,
//      Client-Id=UUID) → 未绑回 activation.code(6 位,屏显引导 xiaozhi.me 绑定);
//      已绑回 mqtt{endpoint,client_id,username,password,publish_topic,subscribe_topic}。
//   2) mqtts://endpoint 连 MQTT(TLS 证书包),订阅 subscribe_topic,发 hello v3
//      transport=udp → 服务端回 hello{session_id,udp{server,port,key,nonce},audio_params}。
//   3) 上行:mic PCM16/16k/60ms → Opus(enc 16k/60ms/DTX)→ 16B 头(nonce 模板+len+ts+seq)
//      +AES-128-CTR(key,头) 密文 → UDP。下行:UDP 16B 头校验(seq 递增)→CTR 解密→Opus 解码
//      →(24k 时线性重采样 16k)→ s_play 喂喇叭。
//   4) 控制面 JSON(MQTT):listen start(mode=manual,PTT 手动分轮)/stop/abort/goodbye;
//      收 stt/tts/llm/goodbye/mcp。2026-12-09 维护者令:交互对齐 qwen_rt 分层 PTT——
//      按住说话、松手发送、播报期按下打断即录;松开后 250ms 容迟内再按=续录;
//      轮长不足 300ms 按废轮 abort 弃发;空闲 180s 自动收会话(下次按压重连)。
// 单任务模型:xz_task 独占 MQTT/UDP/codec;s_up/s_play 流环与 audio_task 解耦。
#include "xz_voice.h"
#include "demo.h"
#include "deepseek.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "mbedtls/aes.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_mac.h"
#include "cJSON.h"
#include "esp_opus_enc.h"
#include "esp_opus_dec.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include <stdlib.h>
#include <unistd.h>

#define XZ_PKT_MAX   1275
#define XZ_PKT_BUF   (XZ_PKT_MAX + 16)
#define XZ_JSON_MAX  1280
#define XZ_UP_CAP    2560      // 上行 mic 字节环 ~80ms@16k(满即丢帧)
#define XZ_PLAY_CAP  3072      // 下行播环 ~96ms@16k
#define XZ_PCM_FRAME 1920      // 60ms@16k int16
#define XZ_PCM_CAP   1440      // 解码输出最大 24k*60ms
#define XZ_HTTP_CAP  2048      // OTA 响应上限(实际 <1KB)
#define XZ_MQ_QUOTA  3072
#define XZ_BIND_WAIT_MS (30u*60u*1000u)

static const char *TAG = "xzv";
static volatile qw_state_t s_state = QW_IDLE;
static volatile bool s_stop, s_want_close;
// ── PTT 状态(2026-12-09):down/released_ms 由 xz_hold(UI 线程)写,经 s_ptt_mux 护;
//    edge/due/rec_due 由 xz_task 独占消费,UI 侧只置 s_press_edge/s_stop_due。──
static portMUX_TYPE s_ptt_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_ptt_down;          // 物理按住
static volatile int64_t s_ptt_release_ms; // 松开时刻(0=未松/未按)
static volatile bool s_press_edge;        // 按下沿:待 xz_task 处理(起录/打断)
static volatile bool s_recording;         // 聆听已起,mic 帧上行中
static volatile int64_t s_stop_due;       // 待执行的松手截止(ms,0=无)
static volatile uint32_t s_rec_frames;    // 本轮已编码帧数(×60ms=真实语音时长,判废轮用)
static int64_t s_last_act_ms;             // 活动水位:空闲 180s 判据
#define XZ_PTT_GRACE_MS 250   // 松开容迟:吞抖动/短促重按(对齐 qwen 250ms)
#define XZ_PTT_MIN_MS   300   // 最小成轮:不足按废轮 abort(对齐 qwen 300ms)
#define XZ_IDLE_MS      (180*1000)   // 空闲收会话(对齐 qwen 180s)
static char s_topic[256];               // MQTT publish_topic
static char s_session[80];
static int  s_rate = 16000;
static int  s_phase;                    // 0待机 1聆听 2思考 3播报
static volatile bool s_tts_stop, s_tts_text;
static int64_t s_last_audio_us, s_phase_t0;
static bool s_reply_seen;

typedef enum { PH_IDLE=0, PH_LISTEN, PH_THINK, PH_SPEAK } xz_phase_t;

static StreamBufferHandle_t s_up, s_play;
static SemaphoreHandle_t s_io_mtx;
static bool s_playing;
static size_t s_fill;                    // 上行凑帧累计字节
static uint32_t s_play_drop;             // 播环满丢帧计数(诊断)

// ── MQTT ──
static esp_mqtt_client_handle_t s_mqtt;
static volatile bool s_mq_conn, s_mq_failed;
static volatile int  s_mq_suback = -1;
typedef struct xz_mq_msg {
    struct xz_mq_msg *next;
    size_t used, total;
    char data[];
} xz_mq_msg_t;
static portMUX_TYPE s_mq_guard = portMUX_INITIALIZER_UNLOCKED;
static xz_mq_msg_t *s_mq_partial, *s_mq_first, *s_mq_last;
static size_t s_mq_queued_bytes;
static volatile bool s_mq_closing;

// ── UDP/音频 ──
static int s_udp = -1;
static mbedtls_aes_context s_aes;
static bool s_aes_init;
static uint8_t s_nonce[16];
static uint8_t s_key[16];
static uint32_t s_tx_seq, s_rx_seq;
static void *s_enc, *s_dec;
static uint8_t *s_pkt;
static int16_t *s_pcm;                   // 960 上行样本/1440 下行样本共用
static bool s_enc_first, s_dec_first;

extern int  prov_linkmode(void);
extern void demo_stream_ds_notify(int kind, const char *txt);
extern void ds_sntp_start(void);

// ── 小工具 ──
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static void notify(int kind, const char *fmt, ...) {
    char buf[384]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    demo_stream_ds_notify(kind, buf);
}
static void mem_mark(const char *at) {
    ESP_LOGI(TAG, "%s stack_free=%u free=%u maxblk=%u", at,
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}
static bool hex16(const char *s, uint8_t out[16]) {
    if (!s || strlen(s) != 32) return false;
    for (int i = 0; i < 16; i++) {
        unsigned v; if (sscanf(s + 2*i, "%2x", &v) != 1) return false; out[i] = (uint8_t)v;
    }
    return true;
}
static const char *jstr(const cJSON *o, const char *k) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}
static bool copy_field(char *dst, size_t cap, const char *src) {
    size_t n = src ? strlen(src) : 0;
    if (!n || n >= cap) return false;
    memcpy(dst, src, n + 1);
    return true;
}

// ── 身份(MAC + NVS 持久 UUID,同参考实现) ──
static bool identity(char mac[18], char uuid[37]) {
    uint8_t id[6]; esp_read_mac(id, ESP_MAC_WIFI_STA);
    snprintf(mac, 18, "%02x:%02x:%02x:%02x:%02x:%02x", id[0],id[1],id[2],id[3],id[4],id[5]);
    nvs_handle_t h; size_t n = 37;
    if (nvs_open("xiaozhi", NVS_READWRITE, &h) != ESP_OK) { uuid[0]=0; return false; }
    if (nvs_get_str(h, "uuid", uuid, &n) != ESP_OK || strlen(uuid) != 36) {
        uint8_t u[16]; esp_fill_random(u, sizeof u);
        u[6] = (u[6] & 15) | 0x40; u[8] = (u[8] & 63) | 0x80;
        snprintf(uuid, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
        if (nvs_set_str(h,"uuid",uuid)!=ESP_OK || nvs_commit(h)!=ESP_OK) uuid[0]=0;
    }
    nvs_close(h);
    return uuid[0] != 0;
}

// ── codec arena:Opus 编码态需 24,528B 连续块;会话期堆易碎,独供 24KiB+64B。
//    xz_task 的 AUD_Codec 大块走此池;OTA TLS 在限定窗口内借池,按地址路由释放。──
#define XZ_ARENA_BYTES (24u * 1024u + 64u)
#define XZ_ARENA_ALIGN 16u
#define XZ_ARENA_HDR   16u
#define XZ_ARENA_SMALL 64u
#define XZ_ARENA_SPLIT 128u
typedef struct { uint32_t span; uint16_t used; uint16_t tls; } xz_blk_t;   // span 含块头
_Static_assert(sizeof(xz_blk_t) <= XZ_ARENA_HDR, "xz arena header exceeds payload offset");
static uint8_t *s_arena;
static xz_blk_t *s_arena_first;
static TaskHandle_t s_arena_owner;
static bool s_tls_loan;
static unsigned s_tls_live;
static portMUX_TYPE s_arena_guard = portMUX_INITIALIZER_UNLOCKED;

static bool arena_has_locked(const void *p) {
    uintptr_t a = (uintptr_t)p;
    return s_arena && a >= (uintptr_t)s_arena && a - (uintptr_t)s_arena < XZ_ARENA_BYTES;
}
static xz_blk_t *arena_next(xz_blk_t *b) { return (xz_blk_t *)((uint8_t *)b + b->span); }
static bool arena_last(xz_blk_t *b) { return (uint8_t *)b + b->span >= s_arena + XZ_ARENA_BYTES; }
static void arena_coalesce_locked(void) {
    for (xz_blk_t *b = s_arena_first; b && !arena_last(b); ) {
        xz_blk_t *n = arena_next(b);
        if (!b->used && !n->used) { b->span += n->span; continue; }
        b = n;
    }
}
static bool arena_all_free_locked(void) {
    if (!s_arena || !s_arena_first) return false;
    for (xz_blk_t *b = s_arena_first;; b = arena_next(b)) {
        if (b->used) return false;
        if (arena_last(b)) return true;
    }
}
static void arena_reset_locked(void) {
    s_arena_first = (xz_blk_t *)s_arena;
    s_arena_first->span = XZ_ARENA_BYTES;
    s_arena_first->used = 0;
    s_arena_first->tls = 0;
}
static void *arena_alloc_locked(size_t size) {
    if (!size || size > XZ_ARENA_BYTES - XZ_ARENA_HDR) return NULL;
    size_t span = (XZ_ARENA_HDR + size + XZ_ARENA_ALIGN - 1) & ~(size_t)(XZ_ARENA_ALIGN - 1);
    for (int pass = 0; pass < 2; pass++) {
        xz_blk_t *b = s_arena_first;
        for (;;) {
            if (!b->used && b->span >= span) {
                if (b->span - span >= XZ_ARENA_SPLIT) {
                    xz_blk_t *r = (xz_blk_t *)((uint8_t *)b + span);
                    r->span = b->span - span; r->used = 0; r->tls = 0;
                    b->span = span;
                }
                b->used = 1; b->tls = 0;
                return (uint8_t *)b + XZ_ARENA_HDR;
            }
            if (arena_last(b)) break;
            b = arena_next(b);
        }
        arena_coalesce_locked();
    }
    return NULL;
}
static void arena_release_locked(void *p) {
    xz_blk_t *b = (xz_blk_t *)((uint8_t *)p - XZ_ARENA_HDR);
    if (b->tls && s_tls_live) s_tls_live--;
    b->used = 0; b->tls = 0;
    arena_coalesce_locked();
}
static bool arena_tls_loan_begin(void) {
    bool ok;
    taskENTER_CRITICAL(&s_arena_guard);
    ok = s_arena && !s_tls_loan && s_arena_owner == xTaskGetCurrentTaskHandle() && arena_all_free_locked();
    if (ok) s_tls_loan = true;
    taskEXIT_CRITICAL(&s_arena_guard);
    return ok;
}
static void arena_tls_loan_end(void) {
    unsigned live;
    taskENTER_CRITICAL(&s_arena_guard);
    if (s_tls_loan && s_arena_owner == xTaskGetCurrentTaskHandle()) s_tls_loan = false;
    live = s_tls_live;
    taskEXIT_CRITICAL(&s_arena_guard);
    if (live) ESP_LOGW(TAG, "tls loan end with %u live blocks", live);
}

// codec 库弱符号覆写:只有 xz_task 的 AUD_Codec 大块走 arena;其余照旧系统堆。
void *media_lib_module_malloc(const char *module, size_t size) {
    void *p = NULL;
    taskENTER_CRITICAL(&s_arena_guard);
    if (s_arena && !s_tls_loan && s_arena_owner && xTaskGetCurrentTaskHandle() == s_arena_owner &&
        module && strcmp(module, "AUD_Codec") == 0 && size > XZ_ARENA_SMALL)
        p = arena_alloc_locked(size);
    taskEXIT_CRITICAL(&s_arena_guard);
    return p ? p : malloc(size);
}
void *media_lib_module_calloc(const char *module, size_t count, size_t size) {
    if (count && size > SIZE_MAX / count) return NULL;
    size_t bytes = count * size;
    void *p = media_lib_module_malloc(module, bytes);
    if (p) memset(p, 0, bytes);
    return p;
}
void media_lib_free(void *pointer) {
    if (!pointer) return;
    bool in_arena;
    taskENTER_CRITICAL(&s_arena_guard);
    in_arena = arena_has_locked(pointer);
    if (in_arena) arena_release_locked(pointer);
    taskEXIT_CRITICAL(&s_arena_guard);
    if (!in_arena) free(pointer);
}
void *media_lib_module_realloc(const char *module, void *pointer, size_t size) {
    if (!pointer) return media_lib_module_malloc(module, size);
    if (!size) { media_lib_free(pointer); return NULL; }
    bool in_arena;
    size_t cap = 0;
    taskENTER_CRITICAL(&s_arena_guard);
    in_arena = arena_has_locked(pointer);
    if (in_arena) {
        xz_blk_t *b = (xz_blk_t *)((uint8_t *)pointer - XZ_ARENA_HDR);
        cap = b->span > XZ_ARENA_HDR ? b->span - XZ_ARENA_HDR : 0;
    }
    taskEXIT_CRITICAL(&s_arena_guard);
    if (!in_arena) return realloc(pointer, size);
    if (size <= cap) return pointer;
    void *n = media_lib_module_malloc(module, size);
    if (n) { memcpy(n, pointer, cap); media_lib_free(pointer); }
    return n;
}

// mbedTLS allocator linker wrap:只在 OTA TLS loan 窗口、owner 任务、大块时借 arena。
extern void *__real_esp_mbedtls_mem_calloc(size_t count, size_t size);
extern void __real_esp_mbedtls_mem_free(void *pointer);
void *__wrap_esp_mbedtls_mem_calloc(size_t count, size_t size) {
    if (count && size > SIZE_MAX / count) return NULL;
    size_t bytes = count * size;
    void *p = NULL;
    taskENTER_CRITICAL(&s_arena_guard);
    if (s_arena && s_tls_loan && s_arena_owner == xTaskGetCurrentTaskHandle() && bytes >= 1024) {
        p = arena_alloc_locked(bytes);
        if (p) {
            xz_blk_t *b = (xz_blk_t *)((uint8_t *)p - XZ_ARENA_HDR);
            b->tls = 1;
            s_tls_live++;
        }
    }
    taskEXIT_CRITICAL(&s_arena_guard);
    if (!p) return __real_esp_mbedtls_mem_calloc(count, size);
    memset(p, 0, bytes);
    return p;
}
void __wrap_esp_mbedtls_mem_free(void *pointer) {
    if (!pointer) return;
    bool in_arena;
    taskENTER_CRITICAL(&s_arena_guard);
    in_arena = arena_has_locked(pointer);
    if (in_arena) arena_release_locked(pointer);
    taskEXIT_CRITICAL(&s_arena_guard);
    if (!in_arena) __real_esp_mbedtls_mem_free(pointer);
}

// ── OTA 云配置 ──
typedef struct { char *body; size_t len; bool overflow; } xz_http_acc_t;
static esp_err_t http_event(esp_http_client_event_t *ev) {
    xz_http_acc_t *acc = ev ? ev->user_data : NULL;
    if (!acc || !acc->body) return ESP_FAIL;
    if (ev->event_id == HTTP_EVENT_ON_DATA && ev->data_len > 0) {
        if ((size_t)ev->data_len > XZ_HTTP_CAP - acc->len) { acc->overflow = true; return ESP_FAIL; }
        memcpy(acc->body + acc->len, ev->data, ev->data_len);
        acc->len += ev->data_len;
        acc->body[acc->len] = 0;
    }
    return ESP_OK;
}
// 返回解析后的根 JSON;activation.code 时填 s_bind_code 并返回带 activation 的根。
static cJSON *cloud_post(void) {
    char mac[18], uuid[37];
    if (!identity(mac, uuid)) { notify(3, "设备身份未就绪"); return NULL; }
    const char *idf = esp_app_get_description()->idf_ver;
    char payload[768];
    int n = snprintf(payload, sizeof payload,
        "{\"version\":2,\"language\":\"zh-CN\",\"flash_size\":8388608,\"psram_size\":0,"
        "\"mac_address\":\"%s\",\"uuid\":\"%s\",\"chip_model_name\":\"esp32c3\","
        "\"application\":{\"name\":\"ai-passport\",\"version\":\"1.9.0-xz\",\"idf_version\":\"%s\"},"
        "\"board\":{\"type\":\"ai-passport-xz\",\"name\":\"ai-passport\",\"mac\":\"%s\"}}",
        mac, uuid, idf ? idf : "?", mac);
    if (n <= 0 || n >= (int)sizeof payload) return NULL;
    xz_http_acc_t acc = {.body = calloc(1, XZ_HTTP_CAP + 1)};
    if (!acc.body) return NULL;
    esp_http_client_config_t cfg = {
        .url = "https://api.tenclass.net/xiaozhi/ota/", .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 8000,
        .event_handler = http_event, .user_data = &acc,
        .buffer_size = 1024, .buffer_size_tx = 1024,
        .disable_auto_redirect = true };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) { free(acc.body); return NULL; }
    esp_http_client_set_header(h, "Activation-Version", "1");
    esp_http_client_set_header(h, "Device-Id", mac);
    esp_http_client_set_header(h, "Client-Id", uuid);
    esp_http_client_set_header(h, "Content-Type", "application/json");
    esp_http_client_set_header(h, "Accept-Language", "zh-CN");
    esp_http_client_set_header(h, "User-Agent", "ai-passport/1.9.0-xz");
    esp_http_client_set_post_field(h, payload, strlen(payload));
    bool loan = arena_tls_loan_begin();
    esp_err_t e = esp_http_client_perform(h);
    int code = esp_http_client_get_status_code(h);
    esp_http_client_cleanup(h);
    if (loan) arena_tls_loan_end();
    cJSON *root = NULL;
    if (e != ESP_OK || code != 200 || acc.overflow || !acc.len) {
        ESP_LOGW(TAG, "ota http err=%s code=%d len=%u", esp_err_to_name(e), code, (unsigned)acc.len);
    } else {
        root = cJSON_Parse(acc.body);
        if (!root) ESP_LOGW(TAG, "ota json parse fail len=%u", (unsigned)acc.len);
    }
    free(acc.body);
    return root;
}
static void cloud_cache_save(const cJSON *mqtt) {
    char *s = cJSON_PrintUnformatted(mqtt);
    if (!s) return;
    nvs_handle_t h;
    if (nvs_open("xzv", NVS_READWRITE, &h) == ESP_OK) {
        if (strlen(s) < 3000) { nvs_set_str(h, "cloud", s); nvs_commit(h); }
        nvs_close(h);
    }
    free(s);
}
static void cloud_cache_clear(void) {
    nvs_handle_t h;
    if (nvs_open("xzv", NVS_READWRITE, &h) == ESP_OK) { nvs_erase_key(h, "cloud"); nvs_commit(h); nvs_close(h); }
}
// 取得 mqtt 配置对象(独立 JSON,调用方转交 mqtt_open 释放)。绑定流程含屏显 6 位码轮询。
static cJSON *cloud_obtain(void) {
    nvs_handle_t h;
    if (nvs_open("xzv", NVS_READONLY, &h) == ESP_OK) {
        size_t n = 0;
        esp_err_t err = nvs_get_str(h, "cloud", NULL, &n);
        if (err == ESP_OK && n > 0 && n < 3072) {
            char *buf = malloc(n);
            if (buf && nvs_get_str(h, "cloud", buf, &n) == ESP_OK) {
                nvs_close(h);
                cJSON *m = cJSON_Parse(buf);
                free(buf);
                if (m) { ESP_LOGI(TAG, "cloud cache hit"); return m; }
            } else {
                free(buf);
                nvs_close(h);
            }
        } else nvs_close(h);
    }
    int64_t deadline = now_ms() + XZ_BIND_WAIT_MS;
    bool have_code = false;
    while (!s_stop && !s_want_close && now_ms() < deadline) {
        cJSON *root = cloud_post();
        if (root) {
            cJSON *act = cJSON_GetObjectItemCaseSensitive(root, "activation");
            const char *code = act ? jstr(act, "code") : NULL;
            cJSON *mqtt = cJSON_GetObjectItemCaseSensitive(root, "mqtt");
            if (code && code[0]) {
                static char shown[24];
                if (!have_code || strcmp(code, shown)) {
                    snprintf(shown, sizeof shown, "%s", code);
                    notify(2, "小智绑定码 %s\n请在 xiaozhi.me 登录绑定", code);
                    have_code = true;
                }
                cJSON_Delete(root);
                for (int i = 0; i < 100 && !s_stop && !s_want_close; i++) vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            if (cJSON_IsObject(mqtt)) {
                cloud_cache_save(mqtt);
                cJSON *m = cJSON_Duplicate(mqtt, 1);
                cJSON_Delete(root);
                return m;
            }
            cJSON_Delete(root);
            notify(3, "小智返回信息不完整");
            return NULL;
        }
        notify(0, "连接小智较慢,重试中");
        for (int i = 0; i < 50 && !s_stop && !s_want_close; i++) vTaskDelay(pdMS_TO_TICKS(100));
    }
    return NULL;
}

// ── MQTT 事件与线程安全消息队列 ──
static void mqtt_event(void *arg, esp_event_base_t base, int32_t event, void *data) {
    (void)arg; (void)base;
    if (event == MQTT_EVENT_CONNECTED) { s_mq_conn = true; ESP_LOGI(TAG, "mqtt connected"); }
    else if (event == MQTT_EVENT_SUBSCRIBED) {
        esp_mqtt_event_handle_t e = data;
        if (e) { s_mq_suback = e->msg_id; ESP_LOGI(TAG, "mqtt suback id=%d", e->msg_id); }
    } else if (event == MQTT_EVENT_UNSUBSCRIBED) ESP_LOGI(TAG, "mqtt unsubscribed");
    else if (event == MQTT_EVENT_PUBLISHED) ESP_LOGI(TAG, "mqtt published mid=%d", data ? ((esp_mqtt_event_handle_t)data)->msg_id : 0);
    else if (event == MQTT_EVENT_DISCONNECTED || event == MQTT_EVENT_ERROR) {
        s_mq_conn = false; s_mq_failed = true;
        if (event == MQTT_EVENT_ERROR) {
            esp_mqtt_event_handle_t e = data;
            if (e && e->error_handle)
                ESP_LOGW(TAG, "mqtt err type=%d esp=%d", e->error_handle->error_type, e->error_handle->esp_tls_last_esp_err);
        }
        ESP_LOGW(TAG, "mqtt disconnected/err");
    }
    else if (event == MQTT_EVENT_DATA && data) {
        if (s_mq_closing || s_mq_failed) return;
        esp_mqtt_event_handle_t e = data;
        ESP_LOGI(TAG, "mqtt data topic=%.*s len=%d off=%d total=%d", e->topic_len, e->topic ? e->topic : "",
                 e->data_len, e->current_data_offset, e->total_data_len);
        if (!e->data || e->data_len <= 0 || e->total_data_len <= 0 || e->total_data_len > XZ_JSON_MAX ||
            e->current_data_offset < 0 || e->current_data_offset + e->data_len > e->total_data_len) return;
        if (e->current_data_offset == 0) {
            free(s_mq_partial);
            s_mq_partial = calloc(1, sizeof(xz_mq_msg_t) + e->total_data_len + 1);
            if (!s_mq_partial) return;
            s_mq_partial->total = e->total_data_len;
        }
        xz_mq_msg_t *p = s_mq_partial;
        if (!p || p->total != (size_t)e->total_data_len || p->used != (size_t)e->current_data_offset) {
            free(s_mq_partial);
            s_mq_partial = NULL;
            return;
        }
        memcpy(p->data + p->used, e->data, e->data_len);
        p->used += e->data_len;
        if (p->used < p->total) return;
        s_mq_partial = NULL;
        p->data[p->total] = 0;
        bool drop = false;
        taskENTER_CRITICAL(&s_mq_guard);
        if (!s_mq_closing && s_mq_queued_bytes + p->total <= XZ_MQ_QUOTA) {
            if (s_mq_last) s_mq_last->next = p; else s_mq_first = p;
            s_mq_last = p;
            s_mq_queued_bytes += p->total;
        } else drop = true;
        taskEXIT_CRITICAL(&s_mq_guard);
        if (drop) { ESP_LOGW(TAG, "mq quota full, drop %uB", (unsigned)p->total); free(p); }
    }
}
// 取一条完整 JSON;调用方 cJSON_Parse 后 free 节点。
static xz_mq_msg_t *mq_take(void) {
    taskENTER_CRITICAL(&s_mq_guard);
    xz_mq_msg_t *p = s_mq_first;
    if (p) {
        s_mq_first = p->next;
        if (!s_mq_first) s_mq_last = NULL;
        p->next = NULL;
        s_mq_queued_bytes -= p->total;
    }
    taskEXIT_CRITICAL(&s_mq_guard);
    return p;
}
static void mq_clear(void) {
    s_mq_closing = true;
    if (s_mqtt) {
        esp_mqtt_client_stop(s_mqtt);
        esp_mqtt_client_destroy(s_mqtt);
        s_mqtt = NULL;
    }
    free(s_mq_partial);
    s_mq_partial = NULL;
    taskENTER_CRITICAL(&s_mq_guard);
    xz_mq_msg_t *p = s_mq_first;
    s_mq_first = s_mq_last = NULL;
    s_mq_queued_bytes = 0;
    taskEXIT_CRITICAL(&s_mq_guard);
    while (p) {
        xz_mq_msg_t *n = p->next;
        free(p);
        p = n;
    }
}

// ── MQTT 连接(mqtts://,凭据来自 cloud mqtt 对象) ──
static bool server_hello(cJSON *j);
typedef struct {
    char endpoint[192], client[256], user[384], pass[512], uri[208], sub[256];
} xz_mqtt_copy_t;
static bool mqtt_open(cJSON **pm) {
    cJSON *m = pm ? *pm : NULL;
    if (!m) return false;
    xz_mqtt_copy_t *t = calloc(1, sizeof(*t));
    bool copied = t &&
        copy_field(t->endpoint, sizeof t->endpoint, jstr(m, "endpoint")) &&
        copy_field(t->client, sizeof t->client, jstr(m, "client_id")) &&
        copy_field(t->user, sizeof t->user, jstr(m, "username")) &&
        copy_field(t->pass, sizeof t->pass, jstr(m, "password")) &&
        copy_field(s_topic, sizeof s_topic, jstr(m, "publish_topic"));
    const char *sub = jstr(m, "subscribe_topic");
    if (copied && sub && strlen(sub) >= sizeof t->sub) copied = false;
    if (copied && sub) memcpy(t->sub, sub, strlen(sub) + 1);
    char sub_copy[256] = {0};
    if (copied && t->sub[0]) memcpy(sub_copy, t->sub, strlen(t->sub) + 1);
    cJSON_Delete(*pm);
    *pm = NULL;
    if (!copied) {
        free(t);
        notify(3, "小智凭据不完整");
        return false;
    }
    if (strchr(t->endpoint, '/') || strchr(t->endpoint, '\r') || strchr(t->endpoint, '\n') ||
        snprintf(t->uri, sizeof t->uri, "mqtts://%s", t->endpoint) >= (int)sizeof t->uri) {
        memset(t, 0, sizeof(*t)); free(t);
        return false;
    }
    esp_mqtt_client_config_t mc = {
        .broker.address.uri = t->uri,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
        .credentials.client_id = t->client,
        .credentials.username = t->user,
        .credentials.authentication.password = t->pass,
        .session.keepalive = 60,
        .network.timeout_ms = 8000,
        .network.reconnect_timeout_ms = 500,
        .network.disable_auto_reconnect = true,
        .task.stack_size = 5120,
        .buffer.size = 1024,
        .buffer.out_size = 1024 };
    s_mq_conn = false; s_mq_failed = false; s_mq_suback = -1; s_mq_closing = false;
    ESP_LOGI(TAG, "mqtt init free=%u maxblk=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    s_mqtt = esp_mqtt_client_init(&mc);
    memset(t, 0, sizeof(*t));
    free(t);
    if (!s_mqtt) { ESP_LOGW(TAG, "mqtt init NULL free=%u maxblk=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)); notify(3, "MQTT 内存不足"); return false; }
    if (esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event, NULL) != ESP_OK ||
        esp_mqtt_client_start(s_mqtt) != ESP_OK) {
        mq_clear(); notify(3, "MQTT 启动失败"); return false;
    }
    int64_t dl = now_ms() + 20000;
    while (!s_mq_conn && !s_mq_failed && !s_stop && !s_want_close && now_ms() < dl)
        vTaskDelay(pdMS_TO_TICKS(100));
    if (!s_mq_conn) { ESP_LOGW(TAG, "mqtt connect timeout/fail"); goto fail; }
    ESP_LOGI(TAG, "mqtt conn ok free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    if (sub_copy[0]) {
        s_mq_suback = -1;
        int id = esp_mqtt_client_subscribe(s_mqtt, sub_copy, 0);
        if (id < 0) { ESP_LOGW(TAG, "mqtt subscribe ret=%d topic=%s", id, sub_copy); goto fail; }
        dl = now_ms() + 10000;
        while (s_mq_suback != id && !s_mq_failed && !s_stop && !s_want_close && now_ms() < dl)
            vTaskDelay(pdMS_TO_TICKS(50));
        if (s_mq_suback != id) { ESP_LOGW(TAG, "suback timeout"); goto fail; }
    }
    // hello v3 / udp
    static const char hello[] =
        "{\"type\":\"hello\",\"version\":3,\"transport\":\"udp\","
        "\"features\":{\"mcp\":false},\"audio_params\":{\"format\":\"opus\","
        "\"sample_rate\":16000,\"channels\":1,\"frame_duration\":60}}";
    int pub_rc = esp_mqtt_client_publish(s_mqtt, s_topic, hello, 0, 0, 0);
    ESP_LOGI(TAG, "hello publish rc=%d topic=%s", pub_rc, s_topic);
    if (pub_rc < 0) goto fail;
    // 等服务端 hello(走 mq 队列),最长 20s
    dl = now_ms() + 20000;
    while (!s_stop && !s_want_close && now_ms() < dl) {
        xz_mq_msg_t *msg = mq_take();
        if (msg) {
            ESP_LOGI(TAG, "hello-wait got: %.160s", msg->data);
            cJSON *j = cJSON_Parse(msg->data);
            free(msg);
            if (j) {
                const char *ty = jstr(j, "type");
                if (ty && !strcmp(ty, "hello")) {
                    bool ok = server_hello(j);
                    cJSON_Delete(j);
                    if (ok) return true;
                    goto fail;
                }
                cJSON_Delete(j);
            }
        } else vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGW(TAG, "server hello timeout");
fail:
    ESP_LOGW(TAG, "mqtt_open fail free=%u maxblk=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    cloud_cache_clear();
    mq_clear();
    if (s_udp >= 0) { close(s_udp); s_udp = -1; }
    return false;
}

// ── UDP 会话(hello 应答里取 server/port/key/nonce) ──
static bool server_hello(cJSON *j) {
    const char *transport = jstr(j, "transport");
    const char *sess = jstr(j, "session_id");
    cJSON *u = cJSON_GetObjectItemCaseSensitive(j, "udp");
    cJSON *a = cJSON_GetObjectItemCaseSensitive(j, "audio_params");
    cJSON *port = u ? cJSON_GetObjectItemCaseSensitive(u, "port") : NULL;
    cJSON *rate = a ? cJSON_GetObjectItemCaseSensitive(a, "sample_rate") : NULL;
    if (!transport || strcmp(transport, "udp") || !sess || !u || !port ||
        !cJSON_IsNumber(port) || port->valueint < 1 || port->valueint > 65535 ||
        !rate || (rate->valueint != 16000 && rate->valueint != 24000))
        return false;
    const char *host = jstr(u, "server"), *key = jstr(u, "key"), *nonce = jstr(u, "nonce");
    if (!host || !key || !nonce) return false;
    if (!hex16(key, s_key) || !hex16(nonce, s_nonce)) return false;
    snprintf(s_session, sizeof s_session, "%s", sess);
    s_rate = rate->valueint;
    char service[8]; snprintf(service, sizeof service, "%d", port->valueint);
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *res = NULL;
    if (getaddrinfo(host, service, &hints, &res) != 0 || !res) return false;
    s_udp = socket(AF_INET, SOCK_DGRAM, 0);
    bool ok = s_udp >= 0 && connect(s_udp, res->ai_addr, res->ai_addrlen) == 0;
    freeaddrinfo(res);
    if (!ok) return false;
    struct timeval tv = {.tv_usec = 20000};
    int rcvbuf = 2 * XZ_PKT_BUF;
    if (setsockopt(s_udp, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) != 0)
        ESP_LOGW(TAG, "udp SO_RCVTIMEO fail errno=%d", errno);
    if (setsockopt(s_udp, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf) != 0)
        ESP_LOGW(TAG, "udp SO_RCVBUF fail errno=%d", errno);
    mbedtls_aes_init(&s_aes); s_aes_init = true;
    if (mbedtls_aes_setkey_enc(&s_aes, s_key, 128) != 0) return false;
    s_tx_seq = s_rx_seq = 0;
    ESP_LOGI(TAG, "udp session up %s:%d rate=%d", host, port->valueint, s_rate);
    return true;
}

// ── Opus 编解码(与参考同参:16k/60ms/mono/DTX;单方向同时只开一个省堆) ──
static bool enc_open(void) {
    if (s_enc) return true;
    esp_opus_enc_config_t ec = ESP_OPUS_ENC_CONFIG_DEFAULT();
    ec.sample_rate = 16000; ec.channel = 1; ec.bits_per_sample = 16;
    ec.bitrate = 16000; ec.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS;
    ec.complexity = 0; ec.enable_dtx = true;
    int r = esp_opus_enc_open(&ec, sizeof ec, &s_enc);
    if (r != ESP_AUDIO_ERR_OK) { s_enc = NULL; ESP_LOGW(TAG, "enc_open rc=%d free=%u maxblk=%u", r, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)); return false; }
    mem_mark("enc_open");
    return true;
}
static void enc_close(void) { if (s_enc) { esp_opus_enc_close(s_enc); s_enc = NULL; } }
static bool dec_open(void) {
    if (s_dec) return true;
    esp_opus_dec_cfg_t dc = {.sample_rate = s_rate, .channel = 1,
        .frame_duration = ESP_OPUS_DEC_FRAME_DURATION_60_MS, .self_delimited = false};
    int r = esp_opus_dec_open(&dc, sizeof dc, &s_dec);
    if (r != ESP_AUDIO_ERR_OK) { s_dec = NULL; ESP_LOGW(TAG, "dec_open rc=%d free=%u maxblk=%u", r, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)); return false; }
    mem_mark("dec_open");
    return true;
}
static void dec_close(void) { if (s_dec) { esp_opus_dec_close(s_dec); s_dec = NULL; } }

// ── AES-128-CTR(每包独立 keystream:counter=16B 头,offset 恒 0) ──
static bool xz_crypt(const uint8_t *in, size_t n, const uint8_t nonce[16], uint8_t *out) {
    uint8_t counter[16], stream[16] = {0};
    size_t off = 0;
    memcpy(counter, nonce, 16);
    return mbedtls_aes_crypt_ctr(&s_aes, n, &off, counter, stream, in, out) == 0;
}

// ── UDP 收发 ──
static bool udp_send_audio(const uint8_t *opus, size_t n) {
    if (!n || n > XZ_PKT_MAX || !s_pkt) return false;
    memcpy(s_pkt, s_nonce, 16);
    s_pkt[2] = (uint8_t)(n >> 8); s_pkt[3] = (uint8_t)n;
    uint32_t stamp = htonl((uint32_t)now_ms());
    uint32_t seq = htonl(++s_tx_seq);
    memcpy(s_pkt + 8, &stamp, 4); memcpy(s_pkt + 12, &seq, 4);
    if (!xz_crypt(opus, n, s_pkt, s_pkt + 16)) return false;
    for (unsigned at = 0; at < 3; at++) {
        if (s_stop || s_want_close) return true;
        int sent = send(s_udp, s_pkt, n + 16, 0);
        if (sent >= 0 && (size_t)sent == n + 16) return true;
        int cause = sent < 0 ? errno : 0;
        bool transient = sent < 0 && (cause == ENOMEM || cause == ENOBUFS ||
            cause == EAGAIN || cause == EWOULDBLOCK || cause == EINTR);
        if (!transient) { ESP_LOGW(TAG, "udp send errno=%d", cause); return false; }
        if (at < 2) vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;   // 拥塞丢帧不判死(同参考)
}
static bool udp_valid(const uint8_t *p, int n, uint32_t *seq) {
    if (n < 17 || n > XZ_PKT_BUF || p[0] != 1) return false;
    if ((((unsigned)p[2] << 8) | p[3]) != (unsigned)(n - 16)) return false;
    uint32_t s = (uint32_t)p[12] << 24 | (uint32_t)p[13] << 16 | (uint32_t)p[14] << 8 | p[15];
    if (s <= s_rx_seq) return false;
    s_rx_seq = s; if (seq) *seq = s;
    return true;
}
static void udp_drain(void) {   // 非聆听期丢弃迟到音频,防止旧包污染
    if (s_udp < 0 || !s_pkt) return;
    for (int i = 0; i < 64; i++) {
        int got = recv(s_udp, s_pkt, XZ_PKT_BUF, MSG_DONTWAIT);
        if (got <= 0) break;
        uint32_t sq;
        if (udp_valid(s_pkt, got, &sq)) { /* 只推进 seq */ }
    }
}

// ── 24k→16k 线性重采样。j=(3i)/2≥i,同缓冲原地写 out[i] 不会踩未读 in[j]/in[j+1]。 ──
static size_t rs_24_16(const int16_t *in, int n_in, int16_t *out, size_t cap) {
    if (n_in < 2) return 0;
    size_t n = ((size_t)n_in * 2u) / 3u;
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; i++) {
        size_t num = i * 3;              // pos = i*1.5
        size_t j = num / 2;
        if (num & 1) {                   // 半点:取相邻两点均值
            size_t j1 = j + 1 < (size_t)n_in ? j + 1 : (size_t)n_in - 1;
            out[i] = (int16_t)(((int32_t)in[j] + in[j1]) / 2);
        } else {
            out[i] = in[j < (size_t)n_in ? j : (size_t)n_in - 1];
        }
    }
    return n;
}

// ── MQTT 控制命令(PTT:listen 恒 manual,手动分轮) ──
static bool mqtt_cmd(const char *type, const char *state) {
    if (!s_mqtt || !s_mq_conn) return false;
    cJSON *j = cJSON_CreateObject();
    if (!j) return false;
    cJSON_AddStringToObject(j, "session_id", s_session);
    cJSON_AddStringToObject(j, "type", type);
    if (state) cJSON_AddStringToObject(j, "state", state);
    if (state && !strcmp(state, "start")) cJSON_AddStringToObject(j, "mode", "manual");
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    bool ok = s && esp_mqtt_client_publish(s_mqtt, s_topic, s, 0, 0, 0) >= 0;
    free(s);
    return ok;
}
static bool listen_start(void) {
    if (!enc_open()) { notify(3, "录音内存不足"); return false; }
    if (!mqtt_cmd("listen", "start")) { notify(3, "聆听指令发送失败"); return false; }
    s_phase = PH_LISTEN; s_phase_t0 = now_ms();
    s_tts_stop = s_tts_text = false; s_reply_seen = false;
    s_last_audio_us = 0;
    if (s_up) xStreamBufferReset(s_up);
    s_fill = 0;                        // 新一轮从零凑帧,防上轮残帧混入
    s_rec_frames = 0;
    return true;
}

// 编码一帧 60ms 上行(s_fill 须已满);失败即断链级错误
static bool ptt_frame_send(void) {
    esp_audio_enc_in_frame_t in = {.buffer = (uint8_t *)s_pcm, .len = XZ_PCM_FRAME};
    esp_audio_enc_out_frame_t out = {.buffer = s_pkt + 16, .len = XZ_PKT_MAX};
    int r = esp_opus_enc_process(s_enc, &in, &out);
    if (r != ESP_AUDIO_ERR_OK) return false;
    if (!s_enc_first) { s_enc_first = true; mem_mark("first enc process"); }
    if (out.encoded_bytes) { s_rec_frames++; return udp_send_audio(s_pkt + 16, out.encoded_bytes); }
    return true;
}

// 松手收尾(xz_task 独占执行):残帧清零垫足发掉→enc 让位→按真实语音时长
// 分流:>=300ms 发 listen stop 走正常回合;<300ms 发 abort 弃发(对齐 qwen 300ms 最小成轮)。
static void ptt_stop_finalize(void) {
    s_recording = false;
    if (s_phase == PH_LISTEN) {
        while (s_fill < XZ_PCM_FRAME) {
            size_t r = xStreamBufferReceive(s_up, (uint8_t *)s_pcm + s_fill,
                                            XZ_PCM_FRAME - s_fill, 0);
            if (!r) { memset((uint8_t *)s_pcm + s_fill, 0, XZ_PCM_FRAME - s_fill); s_fill = XZ_PCM_FRAME; }
            else s_fill += r;
        }
        ptt_frame_send();              // 尾帧:失败也无妨,本轮反正靠 listen stop 定界
        s_fill = 0;
    }
    enc_close();                       // 单向 codec:停录即让位,给解码器腾连续堆
    uint32_t ms = s_rec_frames * 60u;
    if (ms >= XZ_PTT_MIN_MS) {
        mqtt_cmd("listen", "stop");
        s_phase = PH_THINK; s_phase_t0 = now_ms();
        ESP_LOGI(TAG, "listen stop sent speech=%ums", (unsigned)ms);
    } else {
        mqtt_cmd("abort", NULL);       // shortcut:假设 abort 可取消在途聆听,真机验证;不行则服务端空回
        s_phase = PH_IDLE;
        ESP_LOGI(TAG, "short press %ums discarded", (unsigned)ms);
    }
    s_last_act_ms = now_ms();
}

// ── 服务端 JSON 处理(stt/tts/llm/goodbye/mcp;mcp-lite 无工具,忽略) ──
static void handle_msg(cJSON *j) {
    const char *t = jstr(j, "type");
    if (!t) return;
    ESP_LOGI(TAG, "srv msg type=%s", t);
    if (!strcmp(t, "stt")) {
        const char *txt = jstr(j, "text");
        if (txt && txt[0]) notify(1, "%s", txt);
    } else if (!strcmp(t, "tts")) {
        const char *st = jstr(j, "state");
        if (st && !strcmp(st, "start")) {
            s_phase = PH_SPEAK; s_phase_t0 = now_ms();
            if (s_recording) { s_recording = false; s_stop_due = 0; }   // 服务端抢话:本轮录音作废
            enc_close();                      // 单向 codec:让位给解码器
            s_tts_stop = s_tts_text = false; s_reply_seen = false;
            s_last_audio_us = now_ms();
            ESP_LOGI(TAG, "tts start");
        } else if (st && !strcmp(st, "stop")) {
            s_tts_stop = true; s_last_audio_us = now_ms();
            ESP_LOGI(TAG, "tts stop");
        } else if (st && !strcmp(st, "sentence_start")) {
            const char *txt = jstr(j, "text");
            if (txt && txt[0]) { s_tts_text = true; notify(2, "%s", txt); }
        }
    } else if (!strcmp(t, "goodbye")) {
        const char *sid = jstr(j, "session_id");
        if (s_session[0] && (!sid || !sid[0] || !strcmp(sid, s_session))) s_want_close = true;
        else ESP_LOGW(TAG, "goodbye ignored sid=%s", sid ? sid : "(null)");
    }
    // llm/mcp/其余忽略
}

// ── 音频/流环生命期 ──
static bool xz_io_alloc(void) {
    StreamBufferHandle_t up = xStreamBufferCreate(XZ_UP_CAP, 1);
    StreamBufferHandle_t play = xStreamBufferCreate(XZ_PLAY_CAP, 1);
    uint8_t *pkt = malloc(XZ_PKT_BUF);
    int16_t *pcm = malloc(XZ_PCM_CAP * sizeof(int16_t));
    if (up && play && pkt && pcm && s_io_mtx) {
        xSemaphoreTake(s_io_mtx, portMAX_DELAY);
        s_up = up; s_play = play; s_pkt = pkt; s_pcm = pcm;
        xStreamBufferReset(s_up); xStreamBufferReset(s_play);
        xSemaphoreGive(s_io_mtx);
        return true;
    }
    if (up) vStreamBufferDelete(up);
    if (play) vStreamBufferDelete(play);
    free(pkt);
    free(pcm);
    return false;
}
static void xz_io_free(void) {
    if (!s_io_mtx) return;
    xSemaphoreTake(s_io_mtx, portMAX_DELAY);
    if (s_up) { vStreamBufferDelete(s_up); s_up = NULL; }
    if (s_play) { vStreamBufferDelete(s_play); s_play = NULL; }
    free(s_pkt); s_pkt = NULL;
    free(s_pcm); s_pcm = NULL;
    xSemaphoreGive(s_io_mtx);
}

// ── 主任务 ──
static void xz_teardown(void) {
    enc_close(); dec_close();
    mq_clear();
    if (s_udp >= 0) { close(s_udp); s_udp = -1; }
    if (s_aes_init) { mbedtls_aes_free(&s_aes); s_aes_init = false; }
    memset(s_key, 0, sizeof s_key); memset(s_nonce, 0, sizeof s_nonce);
    xz_io_free();
    s_playing = false;
}
static void xz_task(void *arg) {
    (void)arg;
    demo_playback_pause(true);
    taskENTER_CRITICAL(&s_arena_guard);
    arena_reset_locked();
    s_arena_owner = xTaskGetCurrentTaskHandle();
    s_tls_loan = false; s_tls_live = 0;
    taskEXIT_CRITICAL(&s_arena_guard);
    mem_mark("task start");
    s_state = QW_CONNECTING;
    ds_sntp_start();                       // TLS 证书校验要墙钟
    cJSON *mqtt = cloud_obtain();
    bool ok = false;
    if (mqtt && !s_stop && !s_want_close) ok = mqtt_open(&mqtt);
    cJSON_Delete(mqtt);                    // 正常路径 mqtt_open 已接管并置 NULL
    mem_mark("after mqtt_open");
    if (ok && !s_stop && !s_want_close) {
        ok = xz_io_alloc();
        if (!ok) notify(3, "音频缓冲内存不足");
    }
    ESP_LOGI(TAG, "channel ok=%d free=%u maxblk=%u", (int)ok, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (ok && !s_stop && !s_want_close) {
        s_state = QW_ACTIVE;
        s_phase = PH_IDLE;
        s_last_act_ms = now_ms();
        notify(0, "小智已连接,按住说话");
        esp_task_wdt_add(NULL);   // 入网后挂狗:此前 OTA/TLS/绑定轮询阻塞动辄超 5s,挂即必死
        while (ok && !s_stop && !s_want_close) {
            esp_task_wdt_reset();
            // ── PTT 按下沿(2026-12-09):播报/思考=abort 打断即录;闲=起录。
            //    录音中的沿只清挂起的松手(容迟窗内续录),不再 listen_start。──
            if (s_press_edge) {
                s_press_edge = false;
                if (!s_ptt_down) {
                    // 连接期按住、连上前已松手(轮从未起):用户已放弃,整会话收掉重按重连
                    ESP_LOGI(TAG, "press consumed but already released, close");
                    s_want_close = true; break;
                }
                if (s_recording) {
                    s_stop_due = 0;      // 续录:取消上一轮挂起的松手
                } else {
                    if (s_phase == PH_SPEAK || s_phase == PH_THINK) {
                        mqtt_cmd("abort", NULL);
                        if (s_play) xStreamBufferReset(s_play);
                        s_playing = false;
                        dec_close(); enc_close();
                        udp_drain();
                        notify(0, "已打断,说吧");
                        s_phase = PH_IDLE;
                    }
                    if (!enc_open()) notify(3, "录音内存不足");
                    else if (listen_start()) s_recording = true;
                    s_last_act_ms = now_ms();
                    continue;
                }
            }
            // ── PTT 松手收尾:容迟窗到点才真停(再按=续录,已在按下沿消掉)。
            //    锁内只原子认领 due;编码/发布重活在锁外(ptt_stop_finalize)。──
            bool ptt_fire = false;
            portENTER_CRITICAL(&s_ptt_mux);
            if (s_recording && s_stop_due && now_ms() >= s_stop_due) { s_stop_due = 0; ptt_fire = true; }
            portEXIT_CRITICAL(&s_ptt_mux);
            if (ptt_fire) ptt_stop_finalize();
            // 空闲 180s 自动收会话(对齐 qwen);聆听/播报/思考期恒有活动水位
            if (s_recording || s_phase == PH_SPEAK || s_phase == PH_THINK) s_last_act_ms = now_ms();
            else if (!s_ptt_down && now_ms() - s_last_act_ms > XZ_IDLE_MS) {
                ESP_LOGI(TAG, "idle 180s: close session");
                break;
            }
            // MQTT 控制面
            xz_mq_msg_t *msg;
            while ((msg = mq_take())) {
                cJSON *j = cJSON_Parse(msg->data);
                free(msg);
                if (j) { handle_msg(j); cJSON_Delete(j); }
                if (s_want_close || s_stop) break;
            }
            if (s_want_close || s_stop) break;
            if (!s_mq_conn || s_mq_failed) { notify(3, "小智连接断开,请重试"); break; }
            if (s_phase == PH_LISTEN) {
                // 凑足一帧 60ms 再编码(跨拍累计,不丢半帧)
                while (s_fill < XZ_PCM_FRAME && !s_stop && !s_want_close) {
                    size_t r = xStreamBufferReceive(s_up,
                        (uint8_t *)s_pcm + s_fill, XZ_PCM_FRAME - s_fill, pdMS_TO_TICKS(50));
                    if (!r) break;
                    s_fill += r;
                }
                if (s_fill == XZ_PCM_FRAME) {
                    if (!ptt_frame_send()) { ok = false; notify(3, "语音发送失败"); break; }
                    s_fill = 0;
                }
            } else if (s_phase == PH_THINK) {
                // PTT:stop 后等服务端 stt→tts。超时按空回合收(不杀会话):
                // 常见因=短音/噪声轮服务端不回话,整链拆反让用户摸不着头脑。
                if (now_ms() - s_phase_t0 > 15000) {
                    ESP_LOGW(TAG, "think timeout, back idle");
                    notify(3, "没听清,再说一遍");
                    s_phase = PH_IDLE;
                }
                udp_drain();
                vTaskDelay(pdMS_TO_TICKS(10));
            } else if (s_phase == PH_SPEAK) {
                int got = recv(s_udp, s_pkt, XZ_PKT_BUF, 0);   // SO_RCVTIMEO 20ms
                if (got > 0 && udp_valid(s_pkt, got, NULL)) {
                    if (!xz_crypt(s_pkt + 16, (size_t)got - 16, s_pkt, s_pkt + 16)) continue;
                    if (!dec_open()) { notify(3, "播放内存不足"); break; }
                    esp_audio_dec_in_raw_t raw = {.buffer = s_pkt + 16, .len = (size_t)got - 16};
                    esp_audio_dec_out_frame_t frame = {.buffer = (uint8_t *)s_pcm, .len = XZ_PCM_CAP * sizeof(int16_t)};
                    esp_audio_dec_info_t info = {0};
                    int r = esp_opus_dec_decode(s_dec, &raw, &frame, &info);
                    if (r == ESP_AUDIO_ERR_OK && !s_dec_first) { s_dec_first = true; mem_mark("first dec decode"); }
                    if (r == ESP_AUDIO_ERR_OK && frame.decoded_size >= 2) {
                        const int16_t *out; size_t nsamp;
                        if (s_rate == 16000) { out = s_pcm; nsamp = frame.decoded_size / 2; }
                        else { nsamp = rs_24_16(s_pcm, (int)(frame.decoded_size / 2), s_pcm, 960); out = s_pcm; }
                        size_t bytes = nsamp * 2;
                        if (bytes > XZ_PLAY_CAP) bytes = XZ_PLAY_CAP;
                        if (!xz_play_muted()) {
                            size_t put = xStreamBufferSend(s_play, out, bytes, pdMS_TO_TICKS(40));
                            if (put != bytes) s_play_drop++;
                        }
                        s_playing = true;
                        s_last_audio_us = now_ms();
                        if (nsamp) s_reply_seen = true;
                    }
                } else if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    ESP_LOGW(TAG, "udp recv errno=%d", errno); break;
                }
                // 回合收尾:tts stop 后 600ms 无音频 → 回 IDLE 待下一轮 PTT(PTT 无自动连听)
                if (s_tts_stop && now_ms() - s_last_audio_us > 600) {
                    dec_close();
                    ESP_LOGI(TAG, "reply done, idle");
                    s_phase = PH_IDLE;
                    s_last_act_ms = now_ms();
                } else if (s_tts_text && !s_reply_seen && now_ms() - s_phase_t0 > 10000) {
                    notify(3, "未收到语音回复,重试"); break;
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            // 非聆听期排空 mic 环,防陈旧音频
            if (s_phase != PH_LISTEN && s_up) xStreamBufferReset(s_up);
        }
    }
    if (ok || s_state == QW_ACTIVE) {
        if (s_mq_conn) mqtt_cmd("goodbye", NULL);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    bool was_active = s_state == QW_ACTIVE;
    xz_teardown();
    if (was_active && !s_stop) notify(0, "小智通路已关闭");
    portENTER_CRITICAL(&s_ptt_mux);
    s_recording = false; s_stop_due = 0; s_press_edge = false;
    portEXIT_CRITICAL(&s_ptt_mux);
    if (esp_task_wdt_status(NULL) == ESP_OK) esp_task_wdt_delete(NULL);   // 连接失败路径从未挂狗
    taskENTER_CRITICAL(&s_arena_guard);
    s_arena_owner = NULL;
    s_tls_loan = false; s_tls_live = 0;
    uint8_t *arena = s_arena;
    s_arena = NULL; s_arena_first = NULL;
    taskEXIT_CRITICAL(&s_arena_guard);
    if (arena) { memset(arena, 0, XZ_ARENA_BYTES); heap_caps_free(arena); }
    mem_mark("task exit");
    demo_playback_pause(false);
    s_state = QW_IDLE; s_phase = PH_IDLE; s_fill = 0;
    vTaskDelete(NULL);
}

// ── 对外接口(audio_task/UI 侧) ──
bool xz_ready(void) { return prov_linkmode() == 3; }
qw_state_t xz_state(void) { return s_state; }
bool xz_busy(void) { return s_state != QW_IDLE; }
bool xz_want_mic(void) { return s_state == QW_ACTIVE && s_recording; }   // 仅录音期读 mic,播报期不阻塞喇叭写

void xz_open(void) {
    if (s_state != QW_IDLE || s_stop) return;
    if (!xz_ready()) return;
    if (ds_state() != DS_IDLE) ds_turn_abort();
    if (!s_io_mtx) s_io_mtx = xSemaphoreCreateMutex();
    if (!s_io_mtx) { notify(3, "内存不足,开不了小智通路"); return; }
    s_stop = false; s_want_close = false;
    s_fill = 0; s_play_drop = 0; s_enc_first = s_dec_first = false;
    s_rec_frames = 0; s_ptt_release_ms = 0;
    s_state = QW_CONNECTING;
    // 先触发一次 AES 驱动初始化/中断绑定,避免首次语音包在内存紧张时迟到失败。
    mbedtls_aes_context tmp;
    mbedtls_aes_init(&tmp);
    mbedtls_aes_free(&tmp);
    s_arena = heap_caps_aligned_alloc(XZ_ARENA_ALIGN, XZ_ARENA_BYTES, MALLOC_CAP_8BIT);
    if (!s_arena) {
        s_state = QW_IDLE;
        notify(3, "内存不足,小智语音暂不可用");
        ESP_LOGW(TAG, "arena alloc fail free=%u maxblk=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return;
    }
    if (xTaskCreatePinnedToCore(xz_task, "xzv", 27 * 1024, NULL, 5, NULL, 0) != pdPASS) {
        heap_caps_free(s_arena); s_arena = NULL;
        s_state = QW_IDLE;
        notify(3, "内存不足建小智任务");
        return;
    }
    ESP_LOGI(TAG, "xz open free=%u maxblk=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}
void xz_close(void) {
    if (s_state == QW_IDLE) return;
    s_want_close = true;
}
// PTT 键沿(UI 线程):按下=开会话/起录/打断即录;松手=进 250ms 容迟,到点提交或弃发。
void xz_hold(bool on) {
    if (on) {
        if (s_state == QW_IDLE) xz_open();
        if (s_stop) return;
        portENTER_CRITICAL(&s_ptt_mux);
        s_stop_due = 0;                        // 续录:消掉上一轮挂起的松手
        if (!s_ptt_down) {                     // 仅真按下沿置 edge(重按含打断/续录语义,由 task 分相处理)
            s_ptt_down = true;
            s_ptt_release_ms = 0;
            s_press_edge = true;
        }
        portEXIT_CRITICAL(&s_ptt_mux);
    } else {
        portENTER_CRITICAL(&s_ptt_mux);
        if (s_ptt_down) {
            s_ptt_down = false;
            s_ptt_release_ms = now_ms();
            // 恒挂停轮:final 由 s_recording 把关,未录/轮未起自失效;
            // 竞态兜底=松手早于 recording 置位时,起录后立判 due 已过,按 <300ms 废轮弃发(不错杀)。
            s_stop_due = s_ptt_release_ms + XZ_PTT_GRACE_MS;
        }
        portEXIT_CRITICAL(&s_ptt_mux);
    }
}
bool xz_holding(void) { return s_recording; }
bool xz_waiting_for_mic(void) {
    portENTER_CRITICAL(&s_ptt_mux);
    const bool w = s_ptt_down && !s_recording && s_state != QW_IDLE;
    portEXIT_CRITICAL(&s_ptt_mux);
    return w;
}
bool xz_ptt_busy(void) {
    portENTER_CRITICAL(&s_ptt_mux);
    const bool busy = s_ptt_down ||
        (!s_recording ? false :
         (s_stop_due && now_ms() < s_stop_due));
    portEXIT_CRITICAL(&s_ptt_mux);
    return busy || s_recording;   // 录音未收尾期间也锁导航(对齐 qw 的容迟窗语义)
}

bool xz_audio_tick(const int16_t *mic, size_t bytes, uint32_t cur_sr) {
    if (s_state != QW_ACTIVE) return s_state != QW_IDLE;
    if (!s_io_mtx || xSemaphoreTake(s_io_mtx, 0) != pdTRUE) return true;
    bool occupied = true;
    if (s_up && mic && bytes && cur_sr == 16000 && s_recording) {
        if (bytes > XZ_PCM_FRAME) bytes = XZ_PCM_FRAME;
        xStreamBufferSend(s_up, mic, bytes, 0); // 满即丢帧,保实时性
    }
    xSemaphoreGive(s_io_mtx);
    return occupied;
}
bool xz_play_muted(void) {
    static bool cached = true;
    static int64_t next_us;
    int64_t now = esp_timer_get_time();
    if (now >= next_us) {
        extern bool prov_tts_on(void);
        cached = prov_tts_on();
        next_us = now + 2000000;
    }
    // PTT:按住/录音期强制静音(对齐 qwen key_active):打断后残帧不得从喇叭漏出
    return s_ptt_down || s_recording || !cached;
}
size_t xz_play_drain(uint8_t *dst, size_t cap) {
    bool muted = xz_play_muted();
    if (!s_io_mtx || xSemaphoreTake(s_io_mtx, 0) != pdTRUE) return 0;
    size_t n = 0;
    if (s_play) {
        if (muted) xStreamBufferReset(s_play);
        else n = xStreamBufferReceive(s_play, dst, cap, 0);
        s_playing = !muted && (n > 0 || xStreamBufferBytesAvailable(s_play) > 0);
    } else s_playing = false;
    xSemaphoreGive(s_io_mtx);
    return n;
}
bool xz_playing(void) { return s_playing; }
int xz_ui_state(void) {
    if (s_state == QW_CONNECTING) return 2;
    if (s_state != QW_ACTIVE) return 0;
    switch (s_phase) {
    case PH_LISTEN: return 1;
    case PH_SPEAK:  return 3;
    case PH_THINK:  return 2;
    default:        return 0;
    }
}
