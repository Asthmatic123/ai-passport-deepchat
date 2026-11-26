// main/qwen_rt.c —— Qwen realtime 实时语音通路(爵爷 2026-11-25 批,大肥鱼-掌门终案)。
//
// 交互终案(2026-11-27 手势分家):PTT 回合模式——turn_detection=null,轮次边界全由按键定。
// 点按=开会话(仅未开时),双击=关会话(唯一关法);会话中按住 OK≥300ms=录音,松开=commit+response.create 成轮;
// 不足 300ms 的按住=残音弃发(input_audio_buffer.clear)不成轮——播报中轻点即「止播」。
// 播报中按住=先 response.cancel+清播环+弃在途残音(gen/suppress),再录新轮。
// 免提 vad 整路废除:无气口切轮、无环境音污染、无回声自激——打断确定性全在按键。
// 与 DeepSeek 链路互斥:开 qwen 会话须 ds 在 IDLE(demo_stream 调度保证)。
//
// 协议(千问云官方 2026-11-25,爵爷亲贴):wss://cn-beijing.maas.qianwenaiapi.com/api-ws/v1/realtime?model=<m>,
// Bearer 认证;上行 PCM 16k/16bit/mono base64(input_audio_buffer.append);
// 下行 PCM 24k(response.audio.delta),板内 3:2 降采样到 16k 播。
//
// 收发模型:单任务。sockfd 设 SO_RCVTIMEO=150ms 作轮询节拍;超时返回 WANT_READ 视为无数据,
// 趁机发上行。mbedtls 在半帧状态下超时同样回 WANT_READ,帧重组状态留在本模块,安全。
// shortcut: 音画抢占粗粒度——上行发送与帧读同任务分时,极端高负载下上行节拍可漂 ±150ms;
// 升级点=拆 tx/rx 两任务+写互斥(多 4KB 栈),真机听感出问题再上。
#include "qwen_rt.h"
#include "qwen_rt_core.h"
#include "demo.h"
#include "esp_tls.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"
#include "lwip/stats.h"
#include <sys/ioctl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define QW_HEAP_GUARD  25600            // 握手最大单块=inbuf 8192;峰值合计~20-25K(原 48640 无据,2026-11-26 实测碎片化下屡拒,降为务实门槛)
#define QW_MODEL       "qwen-audio-3.1-realtime-flash"   // flash 档快且省;换 plus 改此一处
#define QW_VOICE       "longanqian"   // 千问云文档用名(2026-11-25 PC PoC 实测通)
#define QW_UP_CHUNK    2560             // 80ms @16k/16bit/mono:帧壳(WS+TLS record)开销减半,2026-11-26 上行发送失败案实证小帧吞吐不敷;500ms vad 判尾远长于 80ms,实时性无损
#define QW_PLAY_CAP    6144             // 下行 16k 播环 192ms(流式解码省出 RXBUF 4K 后让出 2K)
#define QW_UPQ_CAP     (QW_UP_CHUNK * 2)  // 上行队列 160ms(80ms×2):整帧+NODELAY 后排空极快,320ms 过奢徒占 arena(2026-11-26)
#define QW_RXBUF_CAP   4096             // WS 文本帧缓冲 4K;超长 audio.delta 由 on_body 流式分段解码,绝不截断
#define QW_TXBUF_CAP   4096             // 上行 JSON 帧(2560B PCM→3416B b64+壳<200B);兼纳 session.update ~2K

static const char *TAG = "qwen";
static volatile qw_state_t s_state = QW_IDLE;
static volatile bool s_stop;
static char s_host[96];
static char s_auth[160];
static volatile bool s_responding;
static volatile bool s_user_hold;       // 按住 OK 中:UI 线程写,audio/qw_task 读
static volatile bool s_want_reopen;   // 会话死因置位,主循环捡走自动重开
static volatile int s_pend;               // bit0=cancel bit1=clear bit2=turn(commit+create):UI/RX 置位,TX 消费
#define QW_PEND_CANCEL 1
#define QW_PEND_CLEAR  2
#define QW_PEND_TURN   4
static volatile uint32_t s_audio_gen;   // 打断代数:qw_hold/speech_started 自增,流在途残音照此弃(2026-11-26 僵尸音根修)
static volatile bool s_suppress;        // 打断后弃音中:整帧直解路径照此吞(流式路径用 s_stream_gen 自查);response.done 落地解封
static StreamBufferHandle_t s_play;
static StreamBufferHandle_t s_up;
static volatile bool s_playing;
static size_t s_aud_in, s_aud_drop, s_aud_trunc, s_aud_maxb;
static bool s_play_primed;
static bool s_aud_stream_on;
static int  s_b64_st;
static uint32_t s_b64_acc;
// 2026-11-26 内存碎片根修:mbedtls 握手把堆打成筛子(inbuf 8K+cert+session 碎块遍布,
// steady ~22K 永不收缩),握毕 maxblk 16K 竟容不下 4K 流环。对策=大对象先钉:
// 握手前先分 arena 供两流环存储(xStreamBufferCreateStatic),碎块任其散落余隙。
static uint8_t *s_arena;                        // play [0,4096) + up [4096,9216) + rxbuf [9216,13312)
static StaticStreamBuffer_t s_play_sb, s_up_sb;
#define QW_ARENA_CAP  (QW_PLAY_CAP + QW_UPQ_CAP + QW_RXBUF_CAP)

extern int  prov_get(const char *key, char *buf, size_t cap);
extern const char *ds_persona_text(void);
extern void demo_stream_ds_notify(int kind, const char *txt);
extern void demo_stream_msg_clear(void);
extern void ds_hist_append(uint8_t role, const char *txt);

// 纯读探key,不写 s_auth/s_host——组串只在 qw_open 建任务前一次性做,
// 否则 UI 每帧调此函数会与 qw_task 读串数据竞争(判官审查 2026-11-25)。
bool qw_ready(void) {
    extern int prov_linkmode(void);        // 2026-11-26 隔离:1=仅 ds,qwen 全链不起
    if (prov_linkmode() == 1) return false;
    char k[128] = "";
    if (prov_get("qkey", k, sizeof(k)) <= 0 || !k[0]) return false;
    return true;
}
qw_state_t qw_state(void) { return s_state; }
bool qw_busy(void) { return s_state != QW_IDLE; }
bool qw_playing(void) { return s_playing; }

// 按住打断(爵爷 2026-11-26 定,同 DS 交互):UI 线程调用。
// 按下沿:清播环(残响立止)+置 cancel 待 qw_task 发 response.cancel+放行上行录入;
// 松开:按住≥300ms=提交本轮;不足 300ms=按下的残响/噪声直接弃发(input_audio_buffer.clear),
//   不 commit——否则点按一下吃 100ms 喇叭回声成轮,屏上冒莫须有转写(爵爷 2026-11-27 三报)。
//   副作用即正用:播报中轻点=止播不录音。按住期间反复调用幂等(清空环无副作用,cancel 只发一次)。
// 2026-11-27 首按失效根修:CONNECTING 期亦吞按下——爵爷按住过连接期,
// 按住判定不可依赖会话已 ACTIVE,否则跨过连接的按住被整段吞掉。
static int64_t s_hold_since;            // 按住起点(us),松开算时长判提交/弃发
void qw_hold(bool on) {
    if (on && !s_user_hold && (s_state == QW_ACTIVE || s_state == QW_CONNECTING) && !s_stop) {
        if (s_play) xStreamBufferReset(s_play);
        s_play_primed = false;
        // PC PoC 实测(2026-11-26):空闲态 cancel 服务端报 invalid_request_error——
        // 只在应答在途(s_responding/播环有货)时才置 cancel_req,余按仅起录不 cancel。
        bool active = s_state == QW_ACTIVE &&
                      (s_responding || (s_play && xStreamBufferBytesAvailable(s_play) > 0));
        if (active) {
            s_audio_gen++;              // 在途残音(服务端已发出的 delta)照此代弃,不清则僵尸音续播
            s_suppress = true;          // 整帧直解路径同步弃,response.done 落地解封
            s_responding = false;       // 当前回复已废,门控/播放态同步归位
            s_pend |= QW_PEND_CANCEL;
            ESP_LOGI(TAG, "按住打断按下:清播+cancel+放开上行 gen=%u", (unsigned)s_audio_gen);
        }
        s_user_hold = true;
        s_hold_since = esp_timer_get_time();
    } else if (!on) {
        if (s_user_hold && s_state == QW_ACTIVE && !s_stop) {
            // 松开分流(2026-11-27 点按按住串根修):时长定生死。
            // ≥300ms=真心说话,commit 成轮;<300ms=点按/双击的残响噪声,clear 弃发不 commit。
            int64_t held_ms = (esp_timer_get_time() - s_hold_since) / 1000;
            if (held_ms >= 300) {
                s_pend |= QW_PEND_TURN;     // 松开=提交本轮(commit+create 由 TX 任务发)
                ESP_LOGI(TAG, "松开提交:按住 %lldms", (long long)held_ms);
            } else {
                s_pend |= QW_PEND_CLEAR;    // 短残音弃发,勿让喇叭回声成一轮
                ESP_LOGI(TAG, "松开弃发:按住仅 %lldms(点按,不成轮)", (long long)held_ms);
            }
        }
        s_user_hold = false;
    }
}

bool qw_holding(void) { return s_user_hold; }

int qw_ui_state(void) {
    switch (s_state) {
    case QW_CONNECTING:
    case QW_CLOSING:  return 2;
    case QW_ACTIVE:   return s_user_hold ? 1 : (s_playing ? 3 : 1);   // PTT:按住=录音态(1红),播报=3,余=1(待说话)
    default:          return 0;
    }
}

// ── WS 写帧(客户端全 masked)。2026-11-26 根修(上行发送失败案):整帧拼齐一次写——
// 原 512B 碎写每帧 7~8 次 syscall,Nagle(小包未确认不续发)+服务器延迟ACK 互钳,
// 吞吐被锁 ~20-50kbps 而上行需 344kbps,差额 30KB/s 积压 lwip 队列 3~4 秒灌满
// 发送缓冲+拖垮堆(实测 17K→3.6K),写超时必爆。整帧写+TCP_NODELAY 双管齐下除根。
static uint8_t s_framebuf[QW_TXBUF_CAP + 14];   // hdr≤4 + mask4 + payload≤4096
static int ws_write_frame(esp_tls_t *tls, uint8_t opcode, const uint8_t *pl, size_t len) {
    if (len > QW_TXBUF_CAP) return -1;                      // 帧上限=JSON 缓冲容量
    size_t hl;
    s_framebuf[0] = 0x80 | opcode;
    if (len < 126)      { s_framebuf[1] = 0x80 | (uint8_t)len; hl = 2; }
    else {
        s_framebuf[1] = 0x80 | 126; s_framebuf[2] = (uint8_t)(len >> 8); s_framebuf[3] = (uint8_t)len; hl = 4;
    }
    uint32_t mask = (uint32_t)esp_timer_get_time() ^ 0xA5A5F00Fu;
    uint8_t mk[4] = { (uint8_t)mask, (uint8_t)(mask >> 8), (uint8_t)(mask >> 16), (uint8_t)(mask >> 24) };
    memcpy(s_framebuf + hl, mk, 4);
    for (size_t i = 0; i < len; i++) s_framebuf[hl + 4 + i] = pl[i] ^ mk[i & 3];
    size_t total = hl + 4 + len;
    size_t off = 0;
    int stall = 0;                              // WANT_WRITE 连续停顿计数
    while (off < total) {
        int r = esp_tls_conn_write(tls, s_framebuf + off, total - off);
        if (r > 0) { off += (size_t)r; stall = 0; continue; }
        // 2026-11-27 上行发送失败根修:r=-26752(SSL_WANT_WRITE)+errno=11 是拥塞暂态——
        // 服务端 flood 残音占管时本端发送缓冲满。原一遇即会话自杀,3 轮交互内必死;
        // 今退让重试:每 40ms 一拍,上限 ~160 拍(6.4s 含单次写内 3s 超时)。
        // WS 帧不可半截丢弃——协议会乱,故帧级只有「写完整」与「真死」两态,无弃帧路。
        if (r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_WANT_READ) {
            if (++stall < 160) {
                esp_task_wdt_reset();           // 停顿期喂狗,勿让 6s 级拥塞被收尸
                vTaskDelay(pdMS_TO_TICKS(40));
                continue;
            }
        }
        ESP_LOGW("qwen", "wrf r=%d errno=%d off=%u tot=%u stall=%d", r, errno, (unsigned)off, (unsigned)total, stall);
        return -1;
    }
    return 0;
}
static int ws_send_text(esp_tls_t *tls, const char *js) {
    return ws_write_frame(tls, 0x1, (const uint8_t *)js, strlen(js));
}

// ── JSON 极小提取:"key":" 起,到未转义引号止;只解常见转义 ──
static bool json_str(const char *js, const char *key, char *out, size_t cap) {
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(js, pat);
    if (!p) return false;
    p += strlen(pat);
    size_t o = 0;
    while (*p && *p != '"' && o + 2 < cap) {
        if (*p == '\\' && p[1]) {
            char c = p[1];
            out[o++] = (c == 'n') ? '\n' : (c == 't') ? '\t' : c;
            p += 2;
        } else out[o++] = *p++;
    }
    out[o] = 0;
    return o > 0;
}

static qw_rs2_t s_rs;
static uint8_t s_pcm_odd;
static bool s_has_odd;
static void push_audio_b64(const char *b64, size_t n, int *st, uint32_t *acc) {
    static uint8_t pcm24[2048];
    static int16_t pcm16[1024];
    size_t off = 0;
    while (off < n) {
        size_t chunk = n - off;
        if (chunk > 2048) chunk = 2048;
        size_t pre = s_has_odd ? 1 : 0;
        if (pre) pcm24[0] = s_pcm_odd;
        size_t got = pre + qw_b64_dec(b64 + off, chunk, pcm24 + pre, sizeof(pcm24) - pre, st, acc);
        if (got & 1) {
            s_pcm_odd = pcm24[got - 1];
            s_has_odd = true;
            got--;
        } else {
            s_has_odd = false;
        }
        size_t n16 = qw_rs24_16((const int16_t *)pcm24, got / 2, pcm16,
                                sizeof(pcm16) / 2, &s_rs);
        if (s_play && n16) {
            size_t put = xStreamBufferSend(s_play, pcm16, n16 * 2, pdMS_TO_TICKS(100));
            s_aud_in += put;
            if (put < n16 * 2) s_aud_drop += (n16 * 2 - put);
        }
        off += chunk;
    }
}

static uint32_t s_stream_gen;           // 本流捕获的打断代:代变即弃(cancel 后服务端在途残音,2026-11-26 僵尸音根修)
static void on_ws_body_chunk(void *cb_ctx, const char *buf, size_t len, bool final) {
    (void)cb_ctx;
    const char *start = NULL;
    if (!s_aud_stream_on) {
        if (final) return;
        if (!strstr(buf, "\"response.audio.delta\"")) return;
        const char *p = strstr(buf, "\"delta\":\"");
        if (!p) return;
        s_aud_stream_on = true;
        s_stream_gen = s_audio_gen;
        s_b64_st = 0; s_b64_acc = 0; s_has_odd = false;
        s_responding = true;
        start = p + 9;
    } else {
        start = buf;
    }
    const char *end_buf = buf + len;
    if (start < end_buf) {
        const char *q = memchr(start, '"', (size_t)(end_buf - start));
        size_t blen = q ? (size_t)(q - start) : (size_t)(end_buf - start);
        if (blen > 0 && s_stream_gen == s_audio_gen) push_audio_b64(start, blen, &s_b64_st, &s_b64_acc);
        else if (blen > 0) s_aud_drop += blen;   // 代变残音:照吞照弃,勿入播环
        if (q) { s_aud_stream_on = false; s_has_odd = false; }
    }
    if (final) { s_aud_stream_on = false; s_has_odd = false; }
}

// ── 事件处理(qw_task 单线程上下文) ──
static void handle_event(esp_tls_t *tls, char *js) {
    char t[64];
    if (!json_str(js, "type", t, sizeof(t))) return;
    if (strcmp(t, "response.audio.delta") != 0 && strcmp(t, "response.audio_transcript.delta") != 0)
        ESP_LOGI(TAG, "rx evt: %s", t);
    if (!strcmp(t, "response.audio.delta")) {
        const char *p = strstr(js, "\"delta\":\"");
        if (!p) return;
        p += 9;
        const char *end = strchr(p, '"');
        size_t blen = end ? (size_t)(end - p) : (strlen(p) & ~3u);
        if (!end) s_aud_trunc++;
        if (blen > s_aud_maxb) s_aud_maxb = blen;
        if (blen < 8) return;
        if (s_suppress) { s_aud_drop += blen; return; }   // 打断后残音:照吞照弃(等 response.done 落地)
        s_responding = true;
        int st = 0; uint32_t acc = 0; s_has_odd = false;
        push_audio_b64(p, blen, &st, &acc);
        s_has_odd = false;
        return;
    }
    if (!strcmp(t, "input_audio_buffer.speech_started")) {
        // 门控正常时播报期上行全是零帧,不该触发;触发即回声漏或用户真插话——
        // 按官方建议:立即清播环+取消,避免自激循环。
        if (s_play) xStreamBufferReset(s_play);
        s_play_primed = false;
        if (s_responding) s_pend |= QW_PEND_CANCEL;   // 2026-11-27:写路全归 TX 任务,RX 落笔即破单写者铁律
        s_responding = false;
        ESP_LOGW(TAG, "speech_started: 播放被打断(疑回声漏/插话)");
        return;
    }
    if (!strcmp(t, "response.created")) {
        // 新回复落地:打断弃音到此为止——注意顺序:cancel 的 done 与 created 可能邻近,
        // 服务端协议保证 cancelled 回复的 done 先发,新回复 created 后到,故此处解封安全。
        s_suppress = false;
        s_responding = true; s_aud_in = 0; s_aud_drop = 0; s_aud_trunc = 0; s_aud_maxb = 0; s_play_primed = false; s_has_odd = false; memset(&s_rs, 0, sizeof(s_rs)); return;
    }
    if (!strcmp(t, "response.done"))    {
        s_responding = false;
        s_suppress = false;             // cancelled 回复 done 落地:残音弃毕解封(新回复未起时静默无妨)
        ESP_LOGI(TAG, "tts done in=%u drop=%u trunc=%u maxb=%u",
                 (unsigned)s_aud_in, (unsigned)s_aud_drop, (unsigned)s_aud_trunc, (unsigned)s_aud_maxb);
        return;
    }
    if (!strcmp(t, "conversation.item.input_audio_transcription.completed")) {
        char tx[512];
        if (json_str(js, "transcript", tx, sizeof(tx))) {
            demo_stream_ds_notify(1, tx);
            ds_hist_append(0, tx);
        }
        return;
    }
    if (!strcmp(t, "response.audio_transcript.done")) {
        char tx[512];
        // PC PoC 实测(2026-11-26):cancel 的回复此事件带空串——空串勿刷气泡勿入史
        if (json_str(js, "transcript", tx, sizeof(tx)) && tx[0]) {
            demo_stream_ds_notify(2, tx);
            ds_hist_append(1, tx);
        }
        return;
    }
    if (!strcmp(t, "error")) {
        char m[160] = "";
        json_str(js, "message", m, sizeof(m));
        ESP_LOGW(TAG, "server error: %s", m);
        demo_stream_ds_notify(3, m[0] ? m : "Qwen服务端报错");
        return;
    }
}

// ── WS 接收:跨拍状态机在 qwen_rt_core.h(qw_ws_recv,host 测试覆盖),
// 此层只做 esp-tls 读写适配。150ms 读超时(WANT_READ)视作「无数据」,
// 帧中任何位置超时皆断点续收,不丢残片不坏帧序(判官必改项 2026-11-25) ──
// 对标 xabc-live:仅当整条 TLS record 已进 socket 缓冲(或 mbedtls 内部有余留)才读,
// 避免 CONFIG_MBEDTLS_DYNAMIC_BUFFER=y 在半包读超时时损坏状态(-0x7100/-0x7200)。
static int tls_record_ready(esp_tls_t *tls) {
    if (esp_tls_get_bytes_avail(tls) > 0) return 1;
    int fd = -1;
    if (esp_tls_get_conn_sockfd(tls, &fd) != ESP_OK || fd < 0) return -1;
    uint8_t h[5];
    int n = recv(fd, h, sizeof(h), MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) return -1;
    if (n < 0) return 0;
    int avail = 0;
    if (ioctl(fd, FIONREAD, &avail) != 0) return 1;
    if (n < (int)sizeof(h)) return avail >= (int)sizeof(h) ? 1 : 0;
    int need = 5 + ((h[3] << 8) | h[4]);
    return (avail >= need || need > 4500) ? 1 : 0;
}
static qw_ws_t s_rx;
static int tls_reader(void *ctx, uint8_t *dst, size_t want) {
    esp_tls_t *tls = (esp_tls_t *)ctx;
    int rr = tls_record_ready(tls);
    if (rr <= 0) return rr;
    int r = esp_tls_conn_read(tls, dst, want);
    if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
    return r > 0 ? r : -1;
}
static uint8_t s_pong_pl[125];            // ping 体原文(未 mask),writer 组 pong 帧用
static volatile uint8_t s_pong_len;       // >0=TX 任务须补发 pong(RX 线程不写 TLS,见下)
// 2026-11-27 收发分家(上行冻死案根修):TLS 写路全部归 TX 任务。
// 单任务时写一帧可拥塞卡顿 3~6 秒,期间 rx/转写/应答全断、续帧再被卡,连环死——
// 串口实证 cancel 后 qw_task 彻底静默。mbedtls 读写两路并发是 esp_websocket_client
// 官方在案模式(写路互斥于同一任务内,读路独线程),安全。
static int tls_pong_writer(void *ctx, const uint8_t *src, size_t len) {
    (void)ctx;
    if (len > sizeof(s_pong_pl)) len = sizeof(s_pong_pl);
    memcpy(s_pong_pl, src, len);
    s_pong_len = (uint8_t)len;            // TX 任务捡走补发;ping 罕见,覆盖无害
    return 0;
}
static int ws_recv_text(esp_tls_t *tls, char *buf, size_t cap, bool *would_block) {
    return qw_ws_recv_ex(&s_rx, tls_reader, tls_pong_writer, tls, buf, cap, would_block,
                         on_ws_body_chunk, NULL);
}

// 上行一帧(从队列取 40ms PCM,base64 打包发出)
static int qw_send_uplink(esp_tls_t *tls, char *txbuf) {
    if (!s_up) return 0;
    uint8_t pcm[QW_UP_CHUNK];
    size_t got = xStreamBufferReceive(s_up, pcm, sizeof(pcm), 0);
    if (!got) return 0;
    int hl = snprintf(txbuf, 80, "{\"type\":\"input_audio_buffer.append\",\"audio\":\"");
    size_t bn = qw_b64_enc(pcm, got, txbuf + hl);
    hl += (int)bn;
    memcpy(txbuf + hl, "\"}", 3);
    return ws_write_frame(tls, 0x1, (uint8_t *)txbuf, (size_t)hl + 2);
}

// ── LAN 泵流实验(2026-11-26 吞吐案):NVS 注入 pump=<IP> 后,会话键触发不连云,
// 改向局域网 PC 裸 TCP 泵流,5s 一报实吞吐——绕开互联网单测板内 RF/lwip 栈。
// LAN 塌则病在板内驱动,窗扩无益;LAN 通则互联网 RTT 是真凶,方向转 PC 中继。
static void pump_task(void *arg) {
    (void)arg;
    s_state = QW_CONNECTING;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        // WAN 吞吐案(2026-11-26):pump 键支持 IP:port——云端 443  RST 太快测不出,
        // 改泵 tcpbin.com:4242(45.79.112.203)等外网 echo 对照 LAN。格式 IP 或 IP:port。
        int port = 8898;
        if (strncmp(s_host, "47.", 3) == 0 || strncmp(s_host, "101.", 4) == 0) port = 443;
        char *colon = strchr(s_host, ':');
        if (colon) { *colon = 0; port = atoi(colon + 1); }
        struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port) };
        inet_aton(s_host, &sa.sin_addr);
        int nd = 1;
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
            static uint8_t buf[2048];
            memset(buf, 0xA5, sizeof(buf));
            int64_t t0 = esp_timer_get_time(), last = t0;
            size_t sent = 0, seg = 0;
            ESP_LOGI("pump", "LAN 泵流开");
            while (!s_stop && esp_timer_get_time() - t0 < 30000000) {
                int r = send(fd, buf, sizeof(buf), 0);
                if (r <= 0) { ESP_LOGW("pump", "send 败 r=%d errno=%d", r, errno); break; }
                sent += r; seg += r;
                int64_t now = esp_timer_get_time();
                if (now - last >= 5000000) {
                    ESP_LOGI("pump", "pump %.1f KB/s total=%uKB heap=%u",
                             seg * 1e6 / (now - last) / 1024.0, (unsigned)(sent / 1024),
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
                    seg = 0; last = now;
                }
            }
            ESP_LOGI("pump", "LAN 泵流毕 total=%uKB", (unsigned)(sent / 1024));
        } else ESP_LOGW("pump", "connect %s:8899 败 errno=%d", s_host, errno);
        close(fd);
    }
    s_state = QW_IDLE;
    demo_stream_ds_notify(0, "泵流毕");
    demo_stream_ds_notify(3, "泵流毕(见串口)");
    vTaskDelete(NULL);
}

// ── TX 任务(2026-11-27 收发分家):TLS 写路独占者。
// 优先级:控制帧(cancel/clear/commit+create)> pong > 上行音频。
// 拥塞卡顿只卡本任务,RX/转写/应答流照转——服务端窗口开则自流。
static volatile esp_tls_t *s_tx_tls;      // TX 任务唯一入口:置位即开工,清零即收口
static volatile const char *s_tx_fail;    // TX 写死时回填,RX 侧认领为会话死因
static void qw_tx_task(void *arg) {
    (void)arg;
    esp_tls_t *tls = (esp_tls_t *)s_tx_tls;
    char *txbuf = (char *)(s_framebuf + 8);   // 与原 qw_task 同一规避区,今归 TX 独占
    esp_task_wdt_add(NULL);
    size_t tx_bytes = 0;
    int64_t last_log = esp_timer_get_time();
    while (!s_stop && !s_tx_fail) {
        esp_task_wdt_reset();
        bool worked = false;
        // ①控制帧最高优先:cancel/clear 立即;turn 须上行尾帧先排空(音频在 TX 队里)
        if (s_pend & QW_PEND_CANCEL) {
            s_pend &= ~QW_PEND_CANCEL;
            if (ws_send_text(tls, "{\"type\":\"response.cancel\"}") != 0) { s_tx_fail = "cancel发送失败"; break; }
            ESP_LOGI(TAG, "按住打断:cancel 已发");
            worked = true;
        }
        if ((s_pend & QW_PEND_CLEAR) && !(s_pend & QW_PEND_CANCEL)) {
            s_pend &= ~QW_PEND_CLEAR;
            if (s_up) xStreamBufferReset(s_up);
            if (ws_send_text(tls, "{\"type\":\"input_audio_buffer.clear\"}") != 0) { s_tx_fail = "clear发送失败"; break; }
            ESP_LOGI(TAG, "短按弃发:clear 已发");
            worked = true;
        }
        if ((s_pend & QW_PEND_TURN) && s_up && xStreamBufferBytesAvailable(s_up) == 0) {
            s_pend &= ~QW_PEND_TURN;
            if (ws_send_text(tls, "{\"type\":\"input_audio_buffer.commit\"}") != 0) { s_tx_fail = "commit发送失败"; break; }
            if (ws_send_text(tls, "{\"type\":\"response.create\"}") != 0) { s_tx_fail = "create发送失败"; break; }
            ESP_LOGI(TAG, "PTT 提交:commit+create 已发");
            worked = true;
        }
        // ②pong 回执
        if (s_pong_len) {
            uint8_t n = s_pong_len; s_pong_len = 0;
            if (ws_write_frame(tls, 0xA, s_pong_pl, n) != 0) { s_tx_fail = "pong发送失败"; break; }
            worked = true;
        }
        // ③上行音频:有货就发,拥塞卡顿只停本任务
        if (s_up && xStreamBufferBytesAvailable(s_up) > 0) {
            size_t before = xStreamBufferBytesAvailable(s_up);
            if (qw_send_uplink(tls, txbuf) != 0) { s_tx_fail = "上行发送失败"; break; }
            tx_bytes += before < QW_UP_CHUNK ? before : QW_UP_CHUNK;
            worked = true;
        }
        int64_t now = esp_timer_get_time();
        if (now - last_log >= 2000000) {
            ESP_LOGI(TAG, "tx_pcm=%uB/s free=%u",
                     (unsigned)(tx_bytes * 1000000ULL / (uint64_t)(now - last_log)),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
            tx_bytes = 0;
            last_log = now;
        }
        if (!worked) vTaskDelay(pdMS_TO_TICKS(15));
    }
    s_tx_tls = NULL;                          // 收口旗标:RX 侧据此 join
    esp_task_wdt_delete(NULL);
    vTaskDelete(NULL);
}

static void qw_task(void *arg) {
    (void)arg;
    esp_tls_t *tls = NULL;
    const char *failmsg = NULL;
    char *rxbuf = NULL, *txbuf = NULL;   // 先声明后赋值:守卫 goto 不得跳过初始化
    bool tx_spawned = false;
    // 守卫先于一切分配:原序先吞 20K+ 缓冲再查,守卫形同虚设反成自杀闸(2026-11-26 六连败);
    // 先查再分,不足则白手退出,碎片不被本任务加剧
    bool wdt_added = false;
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 20480) {
        failmsg = "内存不足TLS";
        ESP_LOGW(TAG, "tls guard free=%u maxblk=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        goto out;
    }
    // 2026-11-26 碎片根修迭代:倒序(TLS 先)虽过验签,却致握毕堆成筛子,4K 流环
    // 无处安放(maxblk 16384 仍败);正序(缓冲先)又挤爆验签连续块。今择中道:
    // 仅大对象(流环存储)先钉 arena——14K 一次拿走,余隙任 mbedtls 碎撒;
    // 小对象(rxbuf/txbuf 各 4K)握毕塞洞即足。握手期无 audio 钩入(会话未 ACTIVE),不碍。
    s_arena = malloc(QW_ARENA_CAP);
    if (s_arena) {
        s_play = xStreamBufferCreateStatic(QW_PLAY_CAP, 1, s_arena, &s_play_sb);
        s_up   = xStreamBufferCreateStatic(QW_UPQ_CAP, 1, s_arena + QW_PLAY_CAP, &s_up_sb);
    }
    if (!s_play || !s_up) { failmsg = "内存不足"; goto out; }
    {
        esp_tls_cfg_t cfg = { .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 10000 };
        tls = esp_tls_init();
        if (!tls) { failmsg = "TLS初始化失败"; goto out; }
        if (esp_tls_conn_new_sync(s_host, strlen(s_host), 443, &cfg, tls) != 1) {
            failmsg = "连不上Qwen服务器"; goto out;
        }
        int fd = -1;
        if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
            struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            struct timeval wtv = { .tv_sec = 3, .tv_usec = 0 };
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wtv, sizeof(wtv));
            int nd = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
        }
        ESP_LOGI(TAG, "tls ok free=%u maxblk=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        // rxbuf 复用 s_arena 尾段,txbuf 复用 s_framebuf+8:握手后零 malloc,不切碎 maxblk
        rxbuf = (char *)(s_arena + QW_PLAY_CAP + QW_UPQ_CAP);
        txbuf = (char *)(s_framebuf + 8);
        // WS 握手
        uint8_t key_raw[16];
        for (int i = 0; i < 16; i++) key_raw[i] = (uint8_t)(esp_timer_get_time() >> (i & 7));
        char key_b64[25];
        qw_b64_enc(key_raw, 16, key_b64);
        int hl = snprintf(txbuf, QW_TXBUF_CAP,
            "GET /api-ws/v1/realtime?model=%s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n"
            "Authorization: %s\r\n\r\n", QW_MODEL, s_host, key_b64, s_auth);
        if (hl >= QW_TXBUF_CAP || esp_tls_conn_write(tls, txbuf, hl) != hl) {
            failmsg = "握手写失败"; goto out;
        }
        int hn = 0;
        while (hn < 2047) {
            int r = esp_tls_conn_read(tls, rxbuf + hn, 1);
            if (r != 1) { failmsg = "握手读失败"; goto out; }
            hn++;
            if (hn >= 4 && !memcmp(rxbuf + hn - 4, "\r\n\r\n", 4)) break;
        }
        rxbuf[hn] = 0;
        if (!strstr(rxbuf, "101")) { failmsg = "握手被拒key错"; goto out; }
        ESP_LOGI(TAG, "ws handshake ok");
        // session.update(人设 JSON 转义:只转 " 与 \,控制字符丢)
        const char *persona = ds_persona_text();
        char esc[1100];
        size_t eo = 0;
        for (const char *p = persona; *p && eo + 3 < sizeof(esc); p++) {
            if (*p == '"' || *p == '\\') esc[eo++] = '\\';
            if ((unsigned char)*p >= 0x20) esc[eo++] = *p;
        }
        esc[eo] = 0;
        int sl = snprintf(txbuf, QW_TXBUF_CAP, "{\"type\":\"session.update\",\"session\":{"
            "\"modalities\":[\"text\",\"audio\"],\"voice\":\"%s\","
            "\"input_audio_format\":\"pcm\",\"output_audio_format\":\"pcm\","
            "\"instructions\":\"%s\","
            "\"turn_detection\":null}}",   // PTT:null=手动 commit 模式(百晓道人调研 2026-11-26:官方原生 push-to-talk,仅首发音频前可设)
            QW_VOICE, esc);
        if (sl >= QW_TXBUF_CAP) { failmsg = "配置帧溢出"; goto out; }
        if (ws_send_text(tls, txbuf) != 0) { failmsg = "配置发送失败"; goto out; }
        s_state = QW_ACTIVE;
        memset(&s_rs, 0, sizeof(s_rs));
        demo_stream_msg_clear();
        demo_stream_ds_notify(0, "Qwen会话已开");
    }

    // 2026-11-27 收发分家:ACTIVE 落定后起 TX 任务,TLS 写路全归它。
    // 本任务自此只管 RX/事件,写拥塞不再冻结应答流。
    s_tx_tls = tls;
    if (xTaskCreate(qw_tx_task, "qwen_tx", 7168, NULL, 6, NULL) != pdPASS) {   // 2026-11-27 栈爆实证:mbedtls 加密路径+2560B帧组帧,4096 必溢(stack protection panic);单任务时代写路吃的是 qw_task 的 8192,对齐给足
        failmsg = "内存不足建TX任务"; s_tx_tls = NULL; goto out;
    }
    tx_spawned = true;

    esp_task_wdt_add(NULL);               // 2026-11-26 判官提示:qwen 任务亦注册,卷入锁死即收尸
    wdt_added = true;
    while (!s_stop) {
        esp_task_wdt_reset();
        // TX 侧写死=会话死因,认领即出
        if (s_tx_fail) { failmsg = s_tx_fail; break; }
        static int64_t last_hb;
        if (esp_timer_get_time() - last_hb > 5000000) {
            last_hb = esp_timer_get_time();
            ESP_LOGI(TAG, "sess hb free=%u maxblk=%u playing=%d",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                     (int)s_playing);
        }
        bool wb;
        int rl = ws_recv_text(tls, rxbuf, QW_RXBUF_CAP, &wb);
        if (rl < 0) { failmsg = s_stop ? NULL : "连接断开"; break; }
        if (rl > 0) handle_event(tls, rxbuf);
        if (wb) vTaskDelay(pdMS_TO_TICKS(20));
    }

out:
    if (wdt_added) esp_task_wdt_delete(NULL);
    bool was_active = (s_state == QW_ACTIVE);
    s_state = QW_CLOSING;
    // TX 收口:先置 stop 令其自退,join 后(TLS 写路再无并发)方可发 close+毁 context
    if (tx_spawned) {
        s_stop = true;
        int wait = 200;                              // 最多 2s:写死循环最长单帧 3s 超时+重试链
        while (s_tx_tls && wait-- > 0) vTaskDelay(pdMS_TO_TICKS(10));
        tx_spawned = false;
    }
    if (tls) {
        if (was_active && !s_tx_fail) ws_write_frame(tls, 0x8, NULL, 0);
        esp_tls_conn_destroy(tls);
    }
    vTaskDelay(pdMS_TO_TICKS(60));        // 等 audio_task 摘钩子
    // 删序铁则:静态流环存储在 s_arena 内,须先 vStreamBufferDelete 再 free(arena),
    // 反序即 use-after-free
    if (s_play) { vStreamBufferDelete(s_play); s_play = NULL; }
    if (s_up)   { vStreamBufferDelete(s_up); s_up = NULL; }
    free(s_arena); s_arena = NULL;
    s_responding = false; s_playing = false;
    s_user_hold = false; s_pend = 0;
    s_state = QW_IDLE;
    if (failmsg) {
        s_want_reopen = true;               // 死因非用户关:主循环自动重开
        ESP_LOGW(TAG, "session fail: %s free=%u maxblk=%u", failmsg,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        demo_stream_ds_notify(0, failmsg);
        demo_stream_ds_notify(3, failmsg);
    } else {
        demo_stream_ds_notify(0, "Qwen会话已关");
    }
    vTaskDelete(NULL);
}

bool qw_want_reopen(void) { bool r = s_want_reopen; s_want_reopen = false; return r; }
extern bool demo_stream_wifi_ok(void);
void qw_open(void) {
    if (!qw_ready()) {
        demo_stream_ds_notify(0, "Qwen未配置key");
        demo_stream_ds_notify(3, "Qwen未配置key");
        return;
    }
    if (!demo_stream_wifi_ok()) {
        demo_stream_ds_notify(0, "WiFi未连,连上再试");
        demo_stream_ds_notify(3, "WiFi未连,连上再试");
        return;
    }
    if (s_state != QW_IDLE) return;
    // 建任务前一次性组串:会话期 qw_ready 纯读,此串无人再写,无竞态
    char k[128] = "";
    prov_get("qkey", k, sizeof(k));
    snprintf(s_auth, sizeof(s_auth), "Bearer %s", k);
    snprintf(s_host, sizeof(s_host), "cn-beijing.maas.qianwenaiapi.com");   // 千问云无空间ID,域名固定
    s_stop = false; s_tx_fail = NULL; s_tx_tls = NULL; s_pend = 0; s_pong_len = 0;
    memset(&s_rx, 0, sizeof(s_rx));          // 新 TCP 流帧边界重起,残态勿入新会话
    s_aud_stream_on = false; s_play_primed = false;
    s_state = QW_CONNECTING;
    // LAN 泵流暗桩:NVS 有 pump=<IP> 即改向局域网裸 TCP 泵流测吞吐,不连云
    char pump[32] = "";
    bool is_pump = prov_get("pump", pump, sizeof(pump)) > 0 && pump[0];
    if (is_pump) snprintf(s_host, sizeof(s_host), "%s", pump);
    if (xTaskCreate(is_pump ? pump_task : qw_task, is_pump ? "pump" : "qwen_rt",
                    8192, NULL, 6, NULL) != pdPASS) {
        s_state = QW_IDLE;                   // 建任务失败即回 IDLE,勿卡 CONNECTING 禁死 DS
        demo_stream_ds_notify(0, "内存不足建Qwen任务败");
        demo_stream_ds_notify(3, "内存不足建Qwen任务败");
    }
}

void qw_close(void) {
    if (s_state == QW_IDLE) return;
    s_stop = true;
}

// ── audio_task 钩子:会话期每 20ms 调。mic 恒按 16k 供给(会话期 codec 锁 16k);
// cur_sr 非 16k(切换瞬间)时本拍丢弃,防错率音进上行 ──
bool qw_audio_tick(const int16_t *mic, size_t bytes, uint32_t cur_sr) {
    if (s_state != QW_ACTIVE || !s_up) return false;
    // 2026-11-26 PTT 终案:上行唯按住 OK 期放行——免提 vad 全废,
    // 环境音/回声/气口切轮三大乱源同除。余时帧照收保 RX 队列不溢,只是不入上行队。
    if (cur_sr != 16000 || !s_user_hold) {
        s_playing = s_responding || (s_play && xStreamBufferBytesAvailable(s_play) > 0);
        return true;
    }
    uint8_t out[QW_UP_CHUNK];
    size_t ob = bytes < sizeof(out) ? bytes : sizeof(out);
    memcpy(out, mic, ob);
    s_playing = s_responding || (s_play && xStreamBufferBytesAvailable(s_play) > 0);
    xStreamBufferSend(s_up, out, ob, 0);  // 满则丢(网络差时丢上行优于堵死音频任务)
    return true;
}

size_t qw_play_drain(uint8_t *dst, size_t cap) {
    if (!s_play) return 0;
    size_t avail = xStreamBufferBytesAvailable(s_play);
    if (!s_play_primed) {
        if (s_responding && avail < 1920) return 0;   // 预填 60ms 再开播,避免首帧即欠载卡顿
        if (avail > 0) s_play_primed = true;
    }
    if (avail == 0) { s_play_primed = false; return 0; }
    return xStreamBufferReceive(s_play, dst, cap, 0);
}
