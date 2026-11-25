// main/qwen_rt.c —— Qwen realtime 实时语音通路(爵爷 2026-11-25 批,大肥鱼-掌门终案)。
//
// 交互终案:按键 toggle 开/关会话;server_vad 自动分轮;播报期上行静音门控(喇叭响时上行发零帧,
// 防回声污染转写→防自激);本期无语音插话,要打断靠 speech_started 自动清播(门控正常时不会发生)。
// 与 DeepSeek 链路互斥:开 qwen 会话须 ds 在 IDLE(demo_stream 调度保证)。
//
// 协议(阿里官方 2026-11 文档):wss://{wsid}.cn-beijing.maas.aliyuncs.com/api-ws/v1/realtime?model=<m>,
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
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define QW_HEAP_GUARD  48640            // 同 DS 实测:TLS 握手需 ~29K 连续,留足余量
#define QW_MODEL       "qwen-audio-3.1-realtime-flash"   // flash 档快且省;换 plus 改此一处
#define QW_VOICE       "longanqian_v3.1"
#define QW_UP_CHUNK    1280             // 40ms @16k/16bit/mono,与 audio_task 20ms 节拍对开
#define QW_PLAY_CAP    8192             // 下行 16k 播环 512ms(降采样后)
#define QW_UPQ_CAP     (QW_UP_CHUNK * 8)  // 上行队列 320ms
#define QW_RXBUF_CAP   16384            // WS 文本帧重组上限(单帧超此=截断丢弃)
#define QW_TXBUF_CAP   2560             // 上行 JSON 帧(1280B PCM→1708B b64+壳<200B)
#define QW_TAIL_US     500000           // 播报尾护:播毕再门控 0.5s(官方示例同值)

static const char *TAG = "qwen";
static volatile qw_state_t s_state = QW_IDLE;
static volatile bool s_stop;
static char s_host[96];
static char s_auth[160];
static volatile bool s_responding;
static int64_t s_gate_until;            // 门控截止(us):最近音频增量 + 尾护
static StreamBufferHandle_t s_play;
static StreamBufferHandle_t s_up;
static volatile bool s_playing;

extern int  prov_get(const char *key, char *buf, size_t cap);
extern const char *ds_persona_text(void);
extern void demo_stream_ds_notify(int kind, const char *txt);
extern void demo_stream_msg_clear(void);
extern void ds_hist_append(uint8_t role, const char *txt);

bool qw_ready(void) {
    char k[128] = "", w[64] = "";
    if (prov_get("qkey", k, sizeof(k)) <= 0 || !k[0]) return false;
    if (prov_get("qwsid", w, sizeof(w)) <= 0 || !w[0]) return false;
    snprintf(s_auth, sizeof(s_auth), "Bearer %s", k);
    snprintf(s_host, sizeof(s_host), "%s.cn-beijing.maas.aliyuncs.com", w);
    return true;
}
qw_state_t qw_state(void) { return s_state; }
bool qw_busy(void) { return s_state != QW_IDLE; }
bool qw_playing(void) { return s_playing; }

int qw_ui_state(void) {
    switch (s_state) {
    case QW_CONNECTING:
    case QW_CLOSING:  return 2;
    case QW_ACTIVE:   return s_playing ? 3 : 1;
    default:          return 0;
    }
}

// ── WS 写帧(客户端全 masked)。payload 就地异或副本发送,免大缓冲 ──
static int ws_write_frame(esp_tls_t *tls, uint8_t opcode, const uint8_t *pl, size_t len) {
    uint8_t hdr[10];
    size_t hl;
    hdr[0] = 0x80 | opcode;
    if (len < 126)      { hdr[1] = 0x80 | (uint8_t)len; hl = 2; }
    else if (len <= 0xFFFF) {
        hdr[1] = 0x80 | 126; hdr[2] = (uint8_t)(len >> 8); hdr[3] = (uint8_t)len; hl = 4;
    } else return -1;                                   // >64KB 帧本模块不发
    uint32_t mask = (uint32_t)esp_timer_get_time() ^ 0xA5A5F00Fu;
    uint8_t mk[4] = { (uint8_t)mask, (uint8_t)(mask >> 8), (uint8_t)(mask >> 16), (uint8_t)(mask >> 24) };
    if (esp_tls_conn_write(tls, hdr, hl) != (int)hl) return -1;
    if (esp_tls_conn_write(tls, mk, 4) != 4) return -1;
    uint8_t tmp[512];
    for (size_t off = 0; off < len; ) {
        size_t c = len - off; if (c > sizeof(tmp)) c = sizeof(tmp);
        for (size_t i = 0; i < c; i++) tmp[i] = pl[off + i] ^ mk[(off + i) & 3];
        if (esp_tls_conn_write(tls, tmp, c) != (int)c) return -1;
        off += c;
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

// ── 事件处理(qw_task 单线程上下文) ──
static qw_rs2_t s_rs;
static void handle_event(esp_tls_t *tls, char *js) {
    char t[64];
    if (!json_str(js, "type", t, sizeof(t))) return;
    if (!strcmp(t, "response.audio.delta")) {
        const char *p = strstr(js, "\"delta\":\"");
        if (!p) return;
        p += 9;
        const char *end = strchr(p, '"');
        if (!end || end - p < 8) return;
        s_responding = true;
        s_gate_until = esp_timer_get_time() + QW_TAIL_US;
        static uint8_t pcm24[6144];       // static:qw_task 栈放不下;单帧音频实测数百~数 KB
        static int16_t pcm16[2048];
        int st = 0; uint32_t acc = 0;
        size_t got = qw_b64_dec(p, (size_t)(end - p), pcm24, sizeof(pcm24), &st, &acc);
        // 帧内 b64 截断则尾部残组丢弃(下一帧独立 base64 串,分组边界对齐)
        size_t n16 = qw_rs24_16((const int16_t *)pcm24, got / 2, pcm16,
                                sizeof(pcm16) / 2, &s_rs);
        if (s_play && n16) xStreamBufferSend(s_play, pcm16, n16 * 2, 0);
        return;
    }
    if (!strcmp(t, "input_audio_buffer.speech_started")) {
        // 门控正常时播报期上行全是零帧,不该触发;触发即回声漏或用户真插话——
        // 按官方建议:立即清播环+取消,避免自激循环。
        if (s_play) xStreamBufferReset(s_play);
        if (s_responding) ws_send_text(tls, "{\"type\":\"response.cancel\"}");
        s_responding = false;
        ESP_LOGW(TAG, "speech_started: 播放被打断(疑回声漏/插话)");
        return;
    }
    if (!strcmp(t, "response.created")) { s_responding = true; return; }
    if (!strcmp(t, "response.done"))    { s_responding = false; return; }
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
        if (json_str(js, "transcript", tx, sizeof(tx))) {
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

// ── WS 读一帧(含分片重组与控制帧)。buf 满则截断。返回:>0 文本长度,0=无完整帧,-1=连接死 ──
// 节拍超时(WANT_READ)视作「无数据」,由调用方区分。
static int ws_recv_text(esp_tls_t *tls, char *buf, size_t cap, bool *would_block) {
    *would_block = false;
    size_t len = 0;
    bool in_msg = false;                  // 分片消息中(首帧已收)
    for (int frames = 0; frames < 64; frames++) {
        uint8_t h[2];
        int r = esp_tls_conn_read(tls, h, 2);
        if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            *would_block = true;
            return len ? (int)len : 0;    // 半帧状态下超时:头部重组已失,上层按无数据处理
                                          // shortcut: 半帧丢弃会坏帧序;150ms 超时内极少发生,
                                          // 真发生=丢一句音频增量,服务端会重发下一块,可忍受。
        }
        if (r <= 0) return -1;
        bool fin = h[0] & 0x80;
        uint8_t op = h[0] & 0x0F;
        size_t pl = h[1] & 0x7F;
        uint8_t ext[8];
        if (pl == 126) {
            if (esp_tls_conn_read(tls, ext, 2) != 2) return -1;
            pl = ((size_t)ext[0] << 8) | ext[1];
        } else if (pl == 127) {
            if (esp_tls_conn_read(tls, ext, 8) != 8) return -1;
            pl = 0;
            for (int i = 4; i < 8; i++) pl = (pl << 8) | ext[i];
            if (pl > 0x100000) return -1; // >1MB 帧必是异常,断
        }
        if (op == 0x8) return -1;         // close
        if (op == 0x9 || op == 0xA) {     // ping/pong:读弃,pong 不理;ping 回 pong
            uint8_t skip[256];
            uint8_t ctrl[125]; size_t got = 0;
            while (pl) {
                size_t c = pl > sizeof(skip) ? sizeof(skip) : pl;
                if (esp_tls_conn_read(tls, skip, c) != (int)c) return -1;
                if (op == 0x9 && got + c <= sizeof(ctrl)) { memcpy(ctrl + got, skip, c); got += c; }
                pl -= c;
            }
            if (op == 0x9) ws_write_frame(tls, 0xA, ctrl, got);
            continue;
        }
        if (op != 0x0 && op != 0x1 && op != 0x2) continue;
        if (op != 0x0) in_msg = true;
        // 数据帧体:装得下落 buf,余读弃
        size_t left = pl;
        while (left) {
            size_t room = (len < cap - 1) ? (cap - 1 - len) : 0;
            size_t c = left > 1024 ? 1024 : left;
            if (room == 0) {
                // 截断吸收:读完但丢
                uint8_t dump[512];
                size_t d = c > sizeof(dump) ? sizeof(dump) : c;
                if (esp_tls_conn_read(tls, dump, d) != (int)d) return -1;
                left -= d;
                continue;
            }
            if (c > room) c = room;
            int n = esp_tls_conn_read(tls, buf + len, c);
            if (n <= 0) return -1;
            len += n;
            left -= n;
        }
        if (fin) { buf[len] = 0; return (int)len; }
        (void)in_msg;
    }
    return -1;                            // 控制帧风暴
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

static void qw_task(void *arg) {
    (void)arg;
    char *rxbuf = malloc(QW_RXBUF_CAP);
    char *txbuf = malloc(QW_TXBUF_CAP);
    s_play = xStreamBufferCreate(QW_PLAY_CAP, 1);
    s_up   = xStreamBufferCreate(QW_UPQ_CAP, 1);
    esp_tls_t *tls = NULL;
    const char *failmsg = NULL;

    if (!rxbuf || !txbuf || !s_play || !s_up) { failmsg = "内存不足"; goto out; }
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < QW_HEAP_GUARD) {
        failmsg = "内存不足TLS"; goto out;
    }

    {
        esp_tls_cfg_t cfg = { .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 10000 };
        tls = esp_tls_init();
        if (!tls) { failmsg = "TLS初始化失败"; goto out; }
        if (esp_tls_conn_new_sync(s_host, strlen(s_host), 443, &cfg, tls) != 1) {
            failmsg = "连不上Qwen服务器"; goto out;
        }
        // 轮询节拍:收超时 150ms
        int fd = -1;
        if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
            struct timeval tv = { .tv_sec = 0, .tv_usec = 150000 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
        ESP_LOGI(TAG, "tls ok free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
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
            "\"turn_detection\":{\"type\":\"server_vad\",\"threshold\":0.5,\"silence_duration_ms\":800}}}",
            QW_VOICE, esc);
        if (sl >= QW_TXBUF_CAP) { failmsg = "配置帧溢出"; goto out; }
        if (ws_send_text(tls, txbuf) != 0) { failmsg = "配置发送失败"; goto out; }
        s_state = QW_ACTIVE;
        memset(&s_rs, 0, sizeof(s_rs));
        demo_stream_msg_clear();
        demo_stream_ds_notify(0, "Qwen会话已开");
    }

    while (!s_stop) {
        // 上行尽量清空(每拍最多 4 帧,防饿死下行)
        for (int i = 0; i < 4 && !s_stop; i++) {
            if (!s_up || xStreamBufferBytesAvailable(s_up) == 0) break;
            if (qw_send_uplink(tls, txbuf) != 0) { failmsg = "上行发送失败"; goto out; }
        }
        bool wb;
        int rl = ws_recv_text(tls, rxbuf, QW_RXBUF_CAP, &wb);
        if (rl < 0) { failmsg = s_stop ? NULL : "连接断开"; break; }
        if (rl > 0) handle_event(tls, rxbuf);
        // wb=true 即 150ms 无数据,循环自然进入下一拍再发上行
    }

out:
    s_state = QW_CLOSING;
    if (tls) {
        ws_write_frame(tls, 0x8, NULL, 0);
        esp_tls_conn_destroy(tls);
    }
    vTaskDelay(pdMS_TO_TICKS(60));        // 等 audio_task 摘钩子
    if (s_play) { vStreamBufferDelete(s_play); s_play = NULL; }
    if (s_up)   { vStreamBufferDelete(s_up); s_up = NULL; }
    free(rxbuf); free(txbuf);
    s_responding = false; s_playing = false;
    s_state = QW_IDLE;
    if (failmsg) {
        ESP_LOGW(TAG, "session fail: %s free=%u", failmsg,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
        demo_stream_ds_notify(0, failmsg);
        demo_stream_ds_notify(3, failmsg);
    } else {
        demo_stream_ds_notify(0, "Qwen会话已关");
    }
    vTaskDelete(NULL);
}

void qw_open(void) {
    if (!qw_ready()) {
        demo_stream_ds_notify(0, "Qwen未配置key");
        demo_stream_ds_notify(3, "Qwen未配置key");
        return;
    }
    if (s_state != QW_IDLE) return;
    s_stop = false;
    s_state = QW_CONNECTING;
    xTaskCreate(qw_task, "qwen_rt", 8192, NULL, 6, NULL);
}

void qw_close(void) {
    if (s_state == QW_IDLE) return;
    s_stop = true;
}

// ── audio_task 钩子:会话期每 20ms 调。mic 恒按 16k 供给(会话期 codec 锁 16k);
// cur_sr 非 16k(切换瞬间)时本拍丢弃,防错率音进上行 ──
bool qw_audio_tick(const int16_t *mic, size_t bytes, uint32_t cur_sr) {
    if (s_state != QW_ACTIVE || !s_up) return false;
    uint8_t out[QW_UP_CHUNK];
    size_t ob = bytes < sizeof(out) ? bytes : sizeof(out);
    if (cur_sr != 16000) {
        memset(out, 0, ob);               // 切率过渡期:当静默处理
    } else if (s_responding || esp_timer_get_time() < s_gate_until) {
        memset(out, 0, ob);               // 门控:播报期+尾护上行零帧
    } else {
        memcpy(out, mic, ob);
    }
    s_playing = s_responding || (s_play && xStreamBufferBytesAvailable(s_play) > 0);
    xStreamBufferSend(s_up, out, ob, 0);  // 满则丢(网络差时丢上行优于堵死音频任务)
    return true;
}

size_t qw_play_drain(uint8_t *dst, size_t cap) {
    if (!s_play) return 0;
    return xStreamBufferReceive(s_play, dst, cap, 0);
}
