// main/qwen_rt.c —— Qwen realtime 实时语音通路(爵爷 2026-11-25 批,大肥鱼-掌门终案)。
//
// 交互终案:按键 toggle 开/关会话;server_vad 自动分轮;播报期上行静音门控(喇叭响时上行发零帧,
// 防回声污染转写→防自激);本期无语音插话,要打断靠 speech_started 自动清播(门控正常时不会发生)。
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
#define QW_PLAY_CAP    4096             // 下行 16k 播环 256ms(512→256ms 为 TLS 验签峰值让路,2026-11-26 alloc4437 失败案)
#define QW_UPQ_CAP     (QW_UP_CHUNK * 2)  // 上行队列 160ms(80ms×2):整帧+NODELAY 后排空极快,320ms 过奢徒占 arena(2026-11-26)
#define QW_RXBUF_CAP   4096             // WS 文本帧重组:音频 delta 帧 ~2.8K,超此截断丢弃(6144→4096 为验签峰值让路)
#define QW_TXBUF_CAP   4096             // 上行 JSON 帧(2560B PCM→3416B b64+壳<200B);兼纳 session.update ~2K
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
// 2026-11-26 内存碎片根修:mbedtls 握手把堆打成筛子(inbuf 8K+cert+session 碎块遍布,
// steady ~22K 永不收缩),握毕 maxblk 16K 竟容不下 4K 流环。对策=大对象先钉:
// 握手前先分 arena 供两流环存储(xStreamBufferCreateStatic),碎块任其散落余隙。
static uint8_t *s_arena;                        // play 存储 [0,4096) + up 存储 [4096,4096+QW_UPQ_CAP)
static StaticStreamBuffer_t s_play_sb, s_up_sb;
#define QW_ARENA_CAP  (QW_PLAY_CAP + QW_UPQ_CAP)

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

int qw_ui_state(void) {
    switch (s_state) {
    case QW_CONNECTING:
    case QW_CLOSING:  return 2;
    case QW_ACTIVE:   return s_playing ? 3 : 1;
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
    while (off < total) {
        int r = esp_tls_conn_write(tls, s_framebuf + off, total - off);
        if (r <= 0) {
            ESP_LOGW("qwen", "wrf r=%d off=%u tot=%u", r, (unsigned)off, (unsigned)total);
            return -1;
        }
        off += (size_t)r;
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

// ── WS 接收:跨拍状态机在 qwen_rt_core.h(qw_ws_recv,host 测试覆盖),
// 此层只做 esp-tls 读写适配。150ms 读超时(WANT_READ)视作「无数据」,
// 帧中任何位置超时皆断点续收,不丢残片不坏帧序(判官必改项 2026-11-25) ──
static qw_ws_t s_rx;
static int tls_reader(void *ctx, uint8_t *dst, size_t want) {
    int r = esp_tls_conn_read((esp_tls_t *)ctx, dst, want);
    if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
    return r > 0 ? r : -1;
}
static uint8_t s_pong_pl[125];            // ping 体原文(未 mask),writer 组 pong 帧用
static int tls_pong_writer(void *ctx, const uint8_t *src, size_t len) {
    if (len > sizeof(s_pong_pl)) len = sizeof(s_pong_pl);
    memcpy(s_pong_pl, src, len);
    return ws_write_frame((esp_tls_t *)ctx, 0xA, s_pong_pl, len);
}
static int ws_recv_text(esp_tls_t *tls, char *buf, size_t cap, bool *would_block) {
    return qw_ws_recv(&s_rx, tls_reader, tls_pong_writer, tls, buf, cap, would_block);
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

static void qw_task(void *arg) {
    (void)arg;
    esp_tls_t *tls = NULL;
    const char *failmsg = NULL;
    char *rxbuf = NULL, *txbuf = NULL;   // 先声明后赋值:守卫 goto 不得跳过初始化
    // 守卫先于一切分配:原序先吞 20K+ 缓冲再查,守卫形同虚设反成自杀闸(2026-11-26 六连败);
    // 先查再分,不足则白手退出,碎片不被本任务加剧
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < QW_HEAP_GUARD) {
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
        // 轮询节拍:收超时 150ms
        int fd = -1;
        if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
            struct timeval tv = { .tv_sec = 0, .tv_usec = 150000 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            // 2026-11-26 死局实证:写无超时,服务器音频洪流灌满 lwip→heap 塌 21K→5K→
            // 写阻塞永堵→喂狗中断 reboot。写超时 1s:堵则败而收会话,不死锁。
            struct timeval wtv = { .tv_sec = 3, .tv_usec = 0 };
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wtv, sizeof(wtv));
            // 2026-11-26 上行发送失败案:Nagle+服务器延迟ACK 互钳锁吞吐(见 ws_write_frame 注),断之
            int nd = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
        }
        ESP_LOGI(TAG, "tls ok free=%u maxblk=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        // 握手缓释后只分小对象(各 4K,塞洞即足);流环大对象已于握手前钉入 arena
        rxbuf = malloc(QW_RXBUF_CAP);
        txbuf = malloc(QW_TXBUF_CAP);
        if (!rxbuf || !txbuf) { failmsg = "内存不足"; goto out; }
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
            "\"turn_detection\":{\"type\":\"server_vad\",\"threshold\":0.5,\"silence_duration_ms\":500}}}",
            QW_VOICE, esc);
        if (sl >= QW_TXBUF_CAP) { failmsg = "配置帧溢出"; goto out; }
        if (ws_send_text(tls, txbuf) != 0) { failmsg = "配置发送失败"; goto out; }
        s_state = QW_ACTIVE;
        memset(&s_rs, 0, sizeof(s_rs));
        demo_stream_msg_clear();
        demo_stream_ds_notify(0, "Qwen会话已开");
    }

    esp_task_wdt_add(NULL);               // 2026-11-26 判官提示:qwen 任务亦注册,卷入锁死即收尸
    while (!s_stop) {
        esp_task_wdt_reset();
        // 上行尽量清空(每拍最多 4 帧,防饿死下行)
        for (int i = 0; i < 4 && !s_stop; i++) {
            if (!s_up || xStreamBufferBytesAvailable(s_up) == 0) break;
            if (qw_send_uplink(tls, txbuf) != 0) { failmsg = "上行发送失败"; goto out; }
        }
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
        // wb=true 即 150ms 无数据,循环自然进入下一拍再发上行
    }

out:
    esp_task_wdt_delete(NULL);
    s_state = QW_CLOSING;
    if (tls) {
        ws_write_frame(tls, 0x8, NULL, 0);
        esp_tls_conn_destroy(tls);
    }
    vTaskDelay(pdMS_TO_TICKS(60));        // 等 audio_task 摘钩子
    // 删序铁则:静态流环存储在 s_arena 内,须先 vStreamBufferDelete 再 free(arena),
    // 反序即 use-after-free
    if (s_play) { vStreamBufferDelete(s_play); s_play = NULL; }
    if (s_up)   { vStreamBufferDelete(s_up); s_up = NULL; }
    free(s_arena); s_arena = NULL;
    free(rxbuf); free(txbuf);
    s_responding = false; s_playing = false;
    s_state = QW_IDLE;
    if (failmsg) {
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

void qw_open(void) {
    if (!qw_ready()) {
        demo_stream_ds_notify(0, "Qwen未配置key");
        demo_stream_ds_notify(3, "Qwen未配置key");
        return;
    }
    if (s_state != QW_IDLE) return;
    // 建任务前一次性组串:会话期 qw_ready 纯读,此串无人再写,无竞态
    char k[128] = "";
    prov_get("qkey", k, sizeof(k));
    snprintf(s_auth, sizeof(s_auth), "Bearer %s", k);
    snprintf(s_host, sizeof(s_host), "cn-beijing.maas.qianwenaiapi.com");   // 千问云无空间ID,域名固定
    s_stop = false;
    memset(&s_rx, 0, sizeof(s_rx));          // 新 TCP 流帧边界重起,残态勿入新会话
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
    // 2026-11-26 根修(上行发送失败案):播报期上行免发零帧——
    // 零帧占满上行带宽(播报+尾护占 90% 时间)却对 vad 毫无用处,纯属烧吞吐,
    // 服务器音频洪流期正是它挤死写路。免发:吞吐立省一半,回声污染亦根除。
    // 代价:插话本就听不见(零帧亦然),无损失;vad 计时连续性服务端自理。
    if (cur_sr != 16000 || s_responding || esp_timer_get_time() < s_gate_until) {
        s_playing = s_responding || (s_play && xStreamBufferBytesAvailable(s_play) > 0);
        return true;                       // 帧照收(保 RX 队列不溢),只是不入上行队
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
    return xStreamBufferReceive(s_play, dst, cap, 0);
}
