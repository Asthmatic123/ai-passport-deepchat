// main/qwen_rt.c —— Qwen realtime 实时语音通路(维护者 2026-11-25 批,大肥鱼-维护者终案)。
//
// 维护者令 2026-12-03:千问全链暂停——prov_linkmode() 恒 1(仅 DS/分步),qw_ready() 恒 false,
// 主路径不会进入;本文件代码原样保留,恢复时改回 provision.c 的 prov_linkmode() 即可。
//
// 交互终案(2026-11-27 PTT/press-to-connect):turn_detection=null,轮次边界全由按键定。
// 未开时按下即连;连接期可继续按住,ACTIVE 后首个有效 mic 节拍才开始供音。
// 松开给 250ms 容迟吞抖动/短促重按;满 300ms=commit+response.create,不足=input_audio_buffer.clear。
// 播报中按下=先本地静音/清播环,再按需 response.cancel;无静音保活,空闲 180s 即断,下次按压重连。
// 免提 vad 整路废除:无气口切轮、无环境音污染、无回声自激——打断确定性全在按键。
// 与 DeepSeek 链路互斥:开 qwen 会话须 ds 在 IDLE(demo_stream 调度保证)。
//
// 协议(千问云官方 2026-11-25,维护者亲贴):wss://cn-beijing.maas.qianwenaiapi.com/api-ws/v1/realtime?model=<m>,
// Bearer 认证;上行 PCM 16k/16bit/mono base64(input_audio_buffer.append);
// 下行 PCM 24k(response.audio.delta),板内 3:2 降采样到 16k 播。
//
// After setup, RX reads events and TX serializes WebSocket writes.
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
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcpip.h"
#ifdef CONFIG_MBEDTLS_DYNAMIC_BUFFER
#include <sys/ioctl.h>
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>


// 2026-12-06 内存止血:千问链已在 provision.c 恒停用,但本文件的会话缓冲
// (s_framebuf/pcm24/pcm16 等)仍常驻 .bss 约 12KB。默认编译为瘦 stub;
// 恢复原链路时在 sdkconfig 打开 QWEN_RT_ENABLED,并放开 prov_linkmode()。
#ifndef CONFIG_QWEN_RT_ENABLED
bool qw_ready(void) { return false; }
qw_state_t qw_state(void) { return QW_IDLE; }
void qw_open(void) {}
void qw_close(void) {}
bool qw_busy(void) { return false; }
void qw_hold(bool on) { (void)on; }
bool qw_holding(void) { return false; }
bool qw_waiting_for_mic(void) { return false; }
bool qw_ptt_busy(void) { return false; }
int qw_ui_state(void) { return 0; }
bool qw_audio_tick(const int16_t *mic24, size_t mic_bytes, uint32_t cur_sr) {
    (void)mic24; (void)mic_bytes; (void)cur_sr; return false;
}
bool qw_play_muted(void) { return true; }
size_t qw_play_drain(uint8_t *dst, size_t cap) { (void)dst; (void)cap; return 0; }
bool qw_playing(void) { return false; }
#else

#define QW_HEAP_GUARD  25600            // 握手最大单块=inbuf 8192;峰值合计~20-25K(原 48640 无据,2026-11-26 实测碎片化下屡拒,降为务实门槛)
#define QW_MODEL       "qwen-audio-3.1-realtime-flash"   // flash 档快且省;换 plus 改此一处
#define QW_VOICE       "longanqian"   // 千问云文档用名(2026-11-25 PC PoC 实测通)
#define QW_UP_CHUNK    2560             // 80ms @16k/16bit/mono
#define QW_PLAY_CAP    6144             // 下行 16k 播环 192ms(流式解码省出 RXBUF 4K 后让出 2K)
#define QW_UPQ_CAP     (QW_UP_CHUNK * 2 + 1)  // Stream buffers reserve one byte.
#define QW_RXBUF_CAP   4096             // WS 文本帧缓冲 4K;超长 audio.delta 由 on_body 流式分段解码,绝不截断
#define QW_TXBUF_CAP   4096             // 上行 JSON 帧(2560B PCM→3416B b64+壳<200B);兼纳 session.update ~2K

static const char *TAG = "qwen";
static volatile qw_state_t s_state = QW_IDLE;
static volatile bool s_stop;
static char s_host[96];
static char s_auth[320];   // item89:"Bearer "+256B key 余量(原160会截断长key)
static volatile bool s_responding;
static qw_ptt_t s_ptt;                    // PTT 状态:仅 s_ptt_mux 内整块读写
static qw_ptt_end_t s_ptt_end;             // Published to TX by the sole PCM producer.
static portMUX_TYPE s_ptt_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t s_last_input_ms; // Most recent queued mic input or session-ready time (ms).
static int s_pend;                        // bit0=cancel bit1=clear bit2=turn(commit+create):GCC atomics 访问
#define QW_PEND_CANCEL 1
#define QW_PEND_CLEAR  2
#define QW_PEND_TURN   4
static volatile uint32_t s_audio_gen;   // 打断代数:qw_hold/speech_started 自增,流在途残音照此弃(2026-11-26 僵尸音根修)
static volatile uint32_t s_turn_gen;    // 本轮 response.create 所属的打断代(PTT 提交时捕获)
static volatile uint32_t s_create_gen;  // TX 真正发出 response.create 时捕获,供 response.created 对代
static volatile bool s_turn_wait;       // PTT 已提交、用户转写未回:UI 显示识别中,不回放上一轮
// 延时分段埋点(2026-11-28 维护者批,调研末节第1条):仅打点不改逻辑。
// t_submit=用户说完(PTT 提交上行尾帧);t_asr=用户转写终稿回;
// t_firstaud=AI 首个音频包到;t_voiced=板端首帧实际出声。
static volatile int64_t s_lat_submit_us, s_lat_asr_us, s_lat_firstaud_us, s_lat_voiced_us;
static volatile bool s_lat_voiced_logged;
static volatile bool s_suppress;        // Keep cancelled audio muted until the next response starts.
#define QW_REPLY_CAP     512            // 静态兜底:会话期堆分配失败时=旧行为
#define QW_REPLY_DYN     1024           // 单盒案(2026-11-30 维护者拍板):dyn 只聚合 s_reply 原文;
                                        // s_msg 恒静态 1024 自行剥离,双盒借块机制整体删除
static char s_resp_id[96];              // 当前 response.id:过滤 cancel 后迟到的旧 response 字幕
static bool s_resp_open;
static uint32_t s_resp_gen;
static bool s_reply_saved;               // 本轮回复已入史上屏(防 transcript.done/response.done 双入口重复)
static char s_reply_static[QW_REPLY_CAP];
static char *s_reply = s_reply_static;  // response.audio_transcript.delta 的累计全文;qw_task 会话期指堆块
static size_t s_reply_cap = sizeof(s_reply_static);
static StreamBufferHandle_t s_play;
static StreamBufferHandle_t s_up;
static volatile bool s_playing;
static size_t s_aud_in, s_aud_drop, s_aud_trunc, s_aud_maxb;
static int64_t s_aud_last_pcm_us, s_aud_max_gap_us;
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
    char k[256] = "";
    if (prov_get("qkey", k, sizeof(k)) <= 0 || !k[0]) return false;
    return true;
}
qw_state_t qw_state(void) { return s_state; }
bool qw_busy(void) { return s_state != QW_IDLE; }
bool qw_playing(void) { return s_playing; }

static int pend_get(void) { return __atomic_load_n(&s_pend, __ATOMIC_RELAXED); }
static void pend_set(int bits) { __atomic_fetch_or(&s_pend, bits, __ATOMIC_RELAXED); }
static void pend_clear(int bits) { __atomic_fetch_and(&s_pend, ~bits, __ATOMIC_RELAXED); }
static void pend_reset(void) { __atomic_store_n(&s_pend, 0, __ATOMIC_RELAXED); }
static void ptt_end(qw_ptt_end_t end) {
    if (end == QW_PTT_SUBMIT) {
        s_turn_gen = s_audio_gen; s_turn_wait = true;
        // 延时埋点:用户说完(上行尾帧定界),开新一轮计时
        s_lat_submit_us = esp_timer_get_time();
        s_lat_asr_us = s_lat_firstaud_us = s_lat_voiced_us = 0;
        s_lat_voiced_logged = false;
    }
    if (end != QW_PTT_NONE) __atomic_fetch_or(&s_pend, end == QW_PTT_SUBMIT ? QW_PEND_TURN : QW_PEND_CLEAR, __ATOMIC_RELAXED);
}
static void ptt_snapshot(bool *down, bool *recording) {
    portENTER_CRITICAL(&s_ptt_mux);
    if (down) *down = s_ptt.down;
    if (recording) *recording = s_ptt.recording;
    portEXIT_CRITICAL(&s_ptt_mux);
}
static void ptt_reset(void) {
    portENTER_CRITICAL(&s_ptt_mux);
    s_ptt = (qw_ptt_t){0};
    s_ptt_end = QW_PTT_NONE;
    portEXIT_CRITICAL(&s_ptt_mux);
}

// PTT 回合(UI 线程调用):250ms 松开容迟吞按键抖动/短促重按;300ms 为最小成轮时长。
// 全新按下沿才清播/取消;容迟窗内重按延续原轮,不重起计时也不重复 cancel。
void qw_hold(bool on) {
    if ((s_state != QW_ACTIVE && s_state != QW_CONNECTING) || s_stop) return;
    const int64_t now = esp_timer_get_time();
    bool fresh = false;
    bool active = false;
    portENTER_CRITICAL(&s_ptt_mux);
    fresh = on && !s_ptt.down && (!s_ptt.released || now - s_ptt.released_at >= QW_PTT_RELEASE_US);
    const qw_ptt_end_t end = qw_ptt_key(&s_ptt, on, now);
    if (end != QW_PTT_NONE) s_ptt_end = end;
    if (fresh) {
        s_suppress = true;
        s_audio_gen++;
        active = (s_state == QW_ACTIVE && s_responding);
    }
    portEXIT_CRITICAL(&s_ptt_mux);
    if (!fresh) return;
    demo_stream_msg_clear();             // 新一轮按下即作废旧卡,松手后不得闪回上一句
    if (s_play) xStreamBufferReset(s_play);
    s_play_primed = false;
    // Stop local playback even if there is no server response left to cancel.
    if (active) {
        s_responding = false;
        pend_set(QW_PEND_CANCEL);
        ESP_LOGI(TAG, "按住打断按下:清播+cancel+放开上行 gen=%u", (unsigned)s_audio_gen);
    }
}

bool qw_holding(void) {
    portENTER_CRITICAL(&s_ptt_mux);
    const bool recording = s_ptt.recording;
    portEXIT_CRITICAL(&s_ptt_mux);
    return recording;
}
bool qw_play_muted(void) {
    portENTER_CRITICAL(&s_ptt_mux);
    const bool key_active = s_ptt.recording || s_ptt.down;
    portEXIT_CRITICAL(&s_ptt_mux);
    // v1.4:tts=0 时静音全部下行(配合 modalities=["text"] 双保险;服务端若仍发 audio.delta 也丢弃)
    // NVS 读仅在会话建立/收键沿刷新,不每帧读
    static bool s_tts_cached = true;
    static int64_t s_tts_next_us;
    int64_t now = esp_timer_get_time();
    if (now >= s_tts_next_us) {
        extern bool prov_tts_on(void);
        s_tts_cached = prov_tts_on();
        s_tts_next_us = now + 2000000;   // 2s 缓存窗,配网页改动重启后才生效(会话期本就不热更)
    }
    return key_active || s_suppress || !s_tts_cached;
}
bool qw_waiting_for_mic(void) {
    portENTER_CRITICAL(&s_ptt_mux);
    const bool waiting = s_ptt.down && !s_ptt.recording;
    portEXIT_CRITICAL(&s_ptt_mux);
    return waiting;
}
bool qw_ptt_busy(void) {
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_ptt_mux);
    const bool busy = s_ptt.down || (s_ptt.released && now - s_ptt.released_at < QW_PTT_RELEASE_US);
    portEXIT_CRITICAL(&s_ptt_mux);
    return busy;
}

int qw_ui_state(void) {
    switch (s_state) {
    case QW_CONNECTING: return 2;
    case QW_ACTIVE:
        if (qw_holding()) return 1;
        if (qw_waiting_for_mic()) return 2;
        if (s_turn_wait) return 2;
        return s_playing ? 3 : 1;
    default:            return 0;
    }
}

// ── WS 写帧(客户端全 masked)。2026-11-26 根修(上行发送失败案):整帧拼齐一次写——
// 原 512B 碎写每帧 7~8 次 syscall,Nagle(小包未确认不续发)+服务器延迟ACK 互钳,
// 吞吐被锁 ~20-50kbps 而上行需 344kbps,差额 30KB/s 积压 lwip 队列 3~4 秒灌满
// 发送缓冲+拖垮堆(实测 17K→3.6K),写超时必爆。整帧写+TCP_NODELAY 双管齐下除根。
static uint8_t s_framebuf[QW_TXBUF_CAP + 14];   // hdr≤4 + mask4 + payload≤4096
// Inspect the PCB only on the lwIP core thread; never retain a PCB/TLS pointer.
static void qw_tcp_stall_snapshot(void *ctx) {
    uintptr_t sample = (uintptr_t)ctx;
    uint16_t port = (uint16_t)sample;
    const bool end = (sample >> 16) != 0;
    const char *phase = end ? "end" : "start";
    for (struct tcp_pcb *pcb = tcp_active_pcbs; pcb; pcb = pcb->next) {
        if (pcb->local_port != port || pcb->remote_port != 443) continue;
        ESP_LOGI(TAG, "tcp stall %s wnd=%u cwnd=%u sndfree=%u q=%u unacked=%d unsent=%d nrtx=%u persist=%u",
                 phase, (unsigned)pcb->snd_wnd, (unsigned)pcb->cwnd, (unsigned)pcb->snd_buf,
                 (unsigned)pcb->snd_queuelen, pcb->unacked != NULL, pcb->unsent != NULL,
                 (unsigned)pcb->nrtx, (unsigned)pcb->persist_probe);
        const struct tcp_seg *head = pcb->unsent;
        if (head) {
            const uint32_t wnd = pcb->cwnd < pcb->snd_wnd ? pcb->cwnd : pcb->snd_wnd;
            const uint32_t need = lwip_ntohl(head->tcphdr->seqno) - pcb->lastack + head->len;
            const unsigned dma_max = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
            ESP_LOGI(TAG, "tcp head %s bytes=%u need=%u limit=%u refs=%u dma_max=%u",
                     phase, (unsigned)head->len, (unsigned)need, (unsigned)wnd,
                     (unsigned)head->p->ref, dma_max);
            // Probe once on the core thread without changing TCP flow control.
            if (!end && pcb->state == ESTABLISHED && !pcb->unacked && need <= wnd) {
                const err_t rc = tcp_output(pcb);
                ESP_LOGI(TAG, "tcp output probe rc=%d unacked=%d", (int)rc, pcb->unacked != NULL);
            }
        }
        return;
    }
    ESP_LOGI(TAG, "tcp stall %s: connection not found", phase);
}

static void qw_request_stall_snapshot(esp_tls_t *tls, bool end) {
    int fd;
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    if (esp_tls_get_conn_sockfd(tls, &fd) != ESP_OK || fd < 0 ||
        getsockname(fd, (struct sockaddr *)&addr, &len) != 0) return;
    uint16_t port;
    if (addr.ss_family == AF_INET) {
        port = ntohs(((struct sockaddr_in *)&addr)->sin_port);
#if LWIP_IPV6
    } else if (addr.ss_family == AF_INET6) {
        port = ntohs(((struct sockaddr_in6 *)&addr)->sin6_port);
#endif
    } else {
        return;
    }
    if (port == 0) return;
    uintptr_t sample = (uintptr_t)port | ((uintptr_t)end << 16);
    err_t err = tcpip_try_callback(qw_tcp_stall_snapshot, (void *)sample);
    if (err != ERR_OK) ESP_LOGW(TAG, "tcp stall snapshot unavailable: %d", (int)err);
}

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
    const int64_t started = esp_timer_get_time();
    const bool closing = opcode == 0x8;
    const int64_t budget_us = closing ? 250000 : 6400000;
    int r = 0, err = 0;
    bool sampled = false;
    while (off < total && (closing || !s_stop) && esp_timer_get_time() - started < budget_us) {
        r = esp_tls_conn_write(tls, s_framebuf + off, total - off);
        if (r > 0) { off += (size_t)r; continue; }
        err = errno;
        if (r != MBEDTLS_ERR_SSL_WANT_WRITE && r != MBEDTLS_ERR_SSL_WANT_READ) break;
        if (!closing && !s_stop && !sampled && esp_timer_get_time() - started >= 500000) {
            sampled = true;
            qw_request_stall_snapshot(tls, false);
        }
        if (!closing) esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    if (off == total) return 0;
    ESP_LOGW(TAG, "wrf r=%d errno=%d off=%u tot=%u elapsed_ms=%lld stop=%d",
             r, err, (unsigned)off, (unsigned)total,
             (long long)((esp_timer_get_time() - started) / 1000), (int)s_stop);
    if (!closing && !s_stop) qw_request_stall_snapshot(tls, true);
    return -1;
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

// response.created 的 id 在嵌套 response 对象里;其余流式事件用顶层 response_id。
static bool json_response_object_id(const char *js, char *out, size_t cap) {
    const char *p = strstr(js, "\"response\":");
    if (!p) return false;
    return json_str(p, "id", out, cap);
}
static bool qw_response_event_current(const char *js) {
    if (!s_resp_open || s_resp_gen != s_audio_gen) return false;
    char rid[sizeof(s_resp_id)] = "";
    if (!json_str(js, "response_id", rid, sizeof(rid)) || !s_resp_id[0]) return true;
    return strcmp(rid, s_resp_id) == 0;
}

// 2026-11-30 残文入史修复:cancel 的回复 transcript.done 仍到达(PC PoC 实测常带空串),
// 但 qw_hold 按下沿 s_audio_gen++ 致 qw_response_event_current 滤掉——s_reply 里
// 被打断前聚合的残文随会话消亡,全屏文字页(hist 数据源)无此条。三个入口共用本助手:
// 正常轮 transcript.done / 打断轮迟到 transcript.done / 打断轮 response.done 兜底。
// 同轮只入一次(s_reply_saved);服务端终稿非空覆盖聚合全文,空串/缺字段留聚合残文;
// response_id 与当前不符=旧轮迟到事件,弃防串台。
static void qw_save_reply(const char *js, bool interrupted) {
    if (s_reply_saved) return;
    char rid[sizeof(s_resp_id)] = "";
    if (s_resp_id[0] && json_str(js, "response_id", rid, sizeof(rid)) && rid[0]
        && strcmp(rid, s_resp_id)) return;
    char srv[QW_REPLY_DYN + 1];
    if (json_str(js, "transcript", srv, sizeof(srv)) && srv[0]) {
        size_t n = strlen(srv);
        if (n > s_reply_cap - 1) {                    // 静态 512 兜底时服务端全文可能超长,按 UTF-8 边界截
            n = s_reply_cap - 1;
            while (n && (((unsigned char)srv[n]) & 0xC0) == 0x80) n--;
        }
        memcpy(s_reply, srv, n); s_reply[n] = 0;
    }
    if (!s_reply[0]) return;
    demo_stream_ds_notify(2, s_reply);
    ds_hist_append(1, s_reply);
    s_reply_saved = true;
    ESP_LOGI(TAG, "reply hist%s len=%u", interrupted ? " (interrupted)" : "", (unsigned)strlen(s_reply));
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
        if (qw_play_muted()) { s_aud_drop += n16 * 2; return; }
        if (s_play && n16) {
            size_t put = xStreamBufferSend(s_play, pcm16, n16 * 2, pdMS_TO_TICKS(100));
            s_aud_in += put;
            if (put) {
                const int64_t now = esp_timer_get_time();
                const int64_t gap = now - s_aud_last_pcm_us;
                if (s_aud_last_pcm_us && gap > s_aud_max_gap_us) s_aud_max_gap_us = gap;
                s_aud_last_pcm_us = now;
            }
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
        if (!qw_play_muted()) s_responding = true;
        start = p + 9;
    } else {
        start = buf;
    }
    const char *end_buf = buf + len;
    if (start < end_buf) {
        const char *q = memchr(start, '"', (size_t)(end_buf - start));
        size_t blen = q ? (size_t)(q - start) : (size_t)(end_buf - start);
        if (blen > 0 && s_stream_gen == s_audio_gen && !qw_play_muted()) {
            push_audio_b64(start, blen, &s_b64_st, &s_b64_acc);
        } else if (blen > 0) {
            s_aud_drop += blen;
        }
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
    if (!strcmp(t, "session.updated")) {
        if (s_state == QW_CONNECTING && !s_stop) {
            s_last_input_ms = (uint32_t)(esp_timer_get_time() / 1000);
            s_state = QW_ACTIVE;
            demo_stream_ds_notify(0, "Qwen会话已开");
        }
        return;
    }
    if (!strcmp(t, "response.audio.delta")) {
        const char *p = strstr(js, "\"delta\":\"");
        if (!p) return;
        // 延时埋点:AI 首个音频包到达(网络段终点)
        if (!s_lat_firstaud_us && s_lat_submit_us)
            s_lat_firstaud_us = esp_timer_get_time();
        p += 9;
        const char *end = strchr(p, '"');
        size_t blen = end ? (size_t)(end - p) : (strlen(p) & ~3u);
        if (!end) s_aud_trunc++;
        if (blen > s_aud_maxb) s_aud_maxb = blen;
        if (blen < 8) return;
        if (qw_play_muted()) { s_aud_drop += blen; return; }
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
        if (s_responding) pend_set(QW_PEND_CANCEL);   // 2026-11-27:写路全归 TX 任务,RX 落笔即破单写者铁律
        s_responding = false;
        ESP_LOGW(TAG, "speech_started: 播放被打断(疑回声漏/插话)");
        return;
    }
    if (!strcmp(t, "response.created")) {
        // Clear any PCM enqueued by a write already in progress at the press edge.
        if (s_suppress && s_play) xStreamBufferReset(s_play);
        bool down = false, recording = false;
        ptt_snapshot(&down, &recording);
        s_suppress = down || recording;
        s_aud_last_pcm_us = 0; s_aud_max_gap_us = 0;
        json_response_object_id(js, s_resp_id, sizeof(s_resp_id));
        s_resp_open = true;
        s_resp_gen = s_create_gen ? s_create_gen : s_audio_gen;
        s_reply[0] = 0;
        s_reply_saved = false;
        s_responding = true; s_aud_in = 0; s_aud_drop = 0; s_aud_trunc = 0; s_aud_maxb = 0; s_play_primed = false; s_has_odd = false; memset(&s_rs, 0, sizeof(s_rs)); return;
    }
    if (!strcmp(t, "response.done"))    {
        const bool cur = qw_response_event_current(js);
        if (cur) { s_responding = false; s_resp_open = false; }
        // 打断轮兜底:transcript.done 未达(服务端省略)时,response.done 补入史残文
        else if (s_resp_open && s_resp_gen != s_audio_gen) qw_save_reply(js, true);
        ESP_LOGI(TAG, "tts done in=%u drop=%u trunc=%u maxb=%u gap_ms=%lld",
                 (unsigned)s_aud_in, (unsigned)s_aud_drop, (unsigned)s_aud_trunc, (unsigned)s_aud_maxb,
                 (long long)(s_aud_max_gap_us / 1000));
        // 延时埋点:单轮汇总。各段缺一即显 -1(打断/超时轮次安全跳过)
        if (cur && s_lat_submit_us) {
            const int64_t end = esp_timer_get_time();
            ESP_LOGI(TAG, "lat seg_asr=%lldms seg_net=%lldms seg_out=%lldms total=%lldms",
                     s_lat_asr_us ? (long long)((s_lat_asr_us - s_lat_submit_us) / 1000) : -1LL,
                     s_lat_firstaud_us ? (long long)((s_lat_firstaud_us - (s_lat_asr_us ? s_lat_asr_us : s_lat_submit_us)) / 1000) : -1LL,
                     s_lat_voiced_us ? (long long)((s_lat_voiced_us - s_lat_firstaud_us) / 1000) : -1LL,
                     (long long)((end - s_lat_submit_us) / 1000));
            s_lat_submit_us = 0;   // 轮毕清零,下轮重计
        }
        return;
    }
    if (!strcmp(t, "conversation.item.input_audio_transcription.completed")) {
        char tx[512];
        if (json_str(js, "transcript", tx, sizeof(tx))) {
            s_turn_wait = false;
            // 延时埋点:用户转写终稿回(seg_asr 段终点)
            if (!s_lat_asr_us && s_lat_submit_us) {
                s_lat_asr_us = esp_timer_get_time();
                ESP_LOGI(TAG, "lat seg_asr=%lldms",
                         (long long)((s_lat_asr_us - s_lat_submit_us) / 1000));
            }
            demo_stream_ds_notify(1, tx);
            ds_hist_append(0, tx);
        }
        return;
    }
    if (!strcmp(t, "response.audio_transcript.delta")) {
        if (!qw_response_event_current(js)) return;
        char d[512];
        if (json_str(js, "delta", d, sizeof(d)) && d[0]) {
            size_t before = strlen(s_reply);
            size_t after = qw_text_append(s_reply, s_reply_cap, d);
            if (after != before) demo_stream_ds_notify(2, s_reply);
        }
        return;
    }
    if (!strcmp(t, "response.audio_transcript.done")) {
        // 2026-11-30 残文入史:正常轮 cur=true;打断轮 gen 自增致 cur=false,
        // 但 s_resp_open 未清且 gen 不符=被打断响应的迟到终稿事件,同样入史一次
        const bool cur = qw_response_event_current(js);
        const bool interrupted = !cur && s_resp_open && s_resp_gen != s_audio_gen;
        if (!cur && !interrupted) return;
        qw_save_reply(js, interrupted);
        return;
    }
    if (!strcmp(t, "error")) {
        char m[160] = "";
        json_str(js, "message", m, sizeof(m));
        ESP_LOGW(TAG, "server error: %s", m);
        if (strstr(m, "no user input was received for 180 seconds")) {
            bool down = false, recording = false;
            ptt_snapshot(&down, &recording);
            if (!down && !recording && !(pend_get() & QW_PEND_TURN)) {
                s_stop = true;
                return;
            }
        }
        demo_stream_ds_notify(3, m[0] ? m : "Qwen服务端报错");
        return;
    }
}

// With dynamic TLS buffers, preserve the legacy record preflight.
#ifdef CONFIG_MBEDTLS_DYNAMIC_BUFFER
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
#endif
static qw_ws_t s_rx;
static int tls_reader(void *ctx, uint8_t *dst, size_t want) {
    esp_tls_t *tls = (esp_tls_t *)ctx;
#ifdef CONFIG_MBEDTLS_DYNAMIC_BUFFER
    int rr = tls_record_ready(tls);
    if (rr <= 0) return rr;
#endif
    // Static TLS buffers retain partial ciphertext on WANT_READ.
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

// 上行一帧:按 TX 选定长度取 PCM,base64 打包发出;返回实际 PCM 字节数
static int qw_send_uplink(esp_tls_t *tls, char *txbuf, size_t want) {
    if (!s_up || !want) return 0;
    uint8_t pcm[QW_UP_CHUNK];
    size_t got = xStreamBufferReceive(s_up, pcm, want, 0);
    if (!got) return 0;
    int hl = snprintf(txbuf, 80, "{\"type\":\"input_audio_buffer.append\",\"audio\":\"");
    size_t bn = qw_b64_enc(pcm, got, txbuf + hl);
    hl += (int)bn;
    memcpy(txbuf + hl, "\"}", 3);
    return ws_write_frame(tls, 0x1, (uint8_t *)txbuf, (size_t)hl + 2) == 0 ? (int)got : -1;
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
static esp_tls_t *volatile s_tx_tls;      // TX 任务唯一入口:置位即开工,清零即收口
static const char *volatile s_tx_fail;    // TX 写死时回填,RX 侧认领为会话死因
static void qw_tx_task(void *arg) {
    (void)arg;
    esp_tls_t *tls = s_tx_tls;
    char *txbuf = (char *)(s_framebuf + 8);   // 与原 qw_task 同一规避区,今归 TX 独占
    esp_task_wdt_add(NULL);
    size_t tx_bytes = 0;
    int64_t last_log = esp_timer_get_time();
    while (!s_stop && !s_tx_fail) {
        esp_task_wdt_reset();
        bool worked = false;
        // ①控制帧最高优先:cancel/clear 立即;turn 须上行尾帧先排空(音频在 TX 队里)
        if (pend_get() & QW_PEND_CANCEL) {
            pend_clear(QW_PEND_CANCEL);
            if (ws_send_text(tls, "{\"type\":\"response.cancel\"}") != 0) { s_tx_fail = "cancel发送失败"; break; }
            ESP_LOGI(TAG, "按住打断:cancel 已发");
            worked = true;
        }
        if ((pend_get() & QW_PEND_CLEAR) && !(pend_get() & QW_PEND_CANCEL)) {
            if (s_up) xStreamBufferReset(s_up);
            if (ws_send_text(tls, "{\"type\":\"input_audio_buffer.clear\"}") != 0) { s_tx_fail = "clear发送失败"; break; }
            pend_clear(QW_PEND_CLEAR);
            ESP_LOGI(TAG, "短按弃发:clear 已发");
            worked = true;
        }
        if ((pend_get() & QW_PEND_TURN) && s_up && xStreamBufferBytesAvailable(s_up) == 0) {
            if (ws_send_text(tls, "{\"type\":\"input_audio_buffer.commit\"}") != 0) { s_tx_fail = "commit发送失败"; break; }
            s_create_gen = s_turn_gen;
            if (ws_send_text(tls, "{\"type\":\"response.create\"}") != 0) { s_tx_fail = "create发送失败"; break; }
            pend_clear(QW_PEND_TURN);
            ESP_LOGI(TAG, "PTT 提交:commit+create 已发");
            worked = true;
        }
        // ②pong 回执
        if (s_pong_len) {
            uint8_t n = s_pong_len; s_pong_len = 0;
            if (ws_write_frame(tls, 0xA, s_pong_pl, n) != 0) { s_tx_fail = "pong发送失败"; break; }
            worked = true;
        }
        if (s_up && !(pend_get() & QW_PEND_CLEAR)) {
            bool flush_tail = (pend_get() & QW_PEND_TURN) != 0;
            size_t want = qw_uplink_chunk_bytes(xStreamBufferBytesAvailable(s_up), QW_UP_CHUNK, flush_tail);
            if (want) {
                int sent = qw_send_uplink(tls, txbuf, want);
                if (sent < 0) { s_tx_fail = "上行发送失败"; break; }
                tx_bytes += (size_t)sent;
                worked |= sent > 0;
            }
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
    esp_task_wdt_delete(NULL);
    s_tx_tls = NULL;                          // 收口旗标:RX 侧据此 join,此后再无 TLS 写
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
        struct timeval send_tv = { .tv_sec = 0, .tv_usec = 250000 };
        if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_tv, sizeof(send_tv)) != 0) {
            failmsg = "上行发送失败"; goto out;
        }
#ifndef CONFIG_MBEDTLS_DYNAMIC_BUFFER
        struct timeval recv_tv = { .tv_sec = 0, .tv_usec = 100000 };
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &recv_tv, sizeof(recv_tv)) != 0) {
            failmsg = "握手读失败"; goto out;
        }
#endif
        // session.update(人设 JSON 转义:只转 " 与 \,控制字符丢)
        // v1.4:persona_on=0 时 instructions 用内置默认,忽略 NVS persona
        extern bool prov_persona_on(void);
        const char *persona = prov_persona_on() ? ds_persona_text() : NULL;
        if (!persona) { extern const char *ds_default_persona(void); persona = ds_default_persona(); }
        char esc[1100];
        size_t eo = 0;
        for (const char *p = persona; *p && eo + 3 < sizeof(esc); p++) {
            if (*p == '"' || *p == '\\') esc[eo++] = '\\';
            if ((unsigned char)*p >= 0x20) esc[eo++] = *p;
        }
        esc[eo] = 0;
        const char *qv = QW_VOICE;   // item84:配网页取消音色选择,Qwen 用默认音色
        // v1.4:tts=0 时 modalities 只发 text(若服务端不认,收到 audio.delta 由 qw_play_muted 丢弃)
        extern bool prov_tts_on(void);
        const bool tts_on_now = prov_tts_on();
        const char *modalities = tts_on_now ? "\"modalities\":[\"text\",\"audio\"]" : "\"modalities\":[\"text\"]";
        int sl = snprintf(txbuf, QW_TXBUF_CAP, "{\"type\":\"session.update\",\"session\":{"
            "%s,\"voice\":\"%s\","
            "\"input_audio_format\":\"pcm\",\"output_audio_format\":\"pcm\","
            "\"instructions\":\"%s\","
            "\"turn_detection\":null}}",   // PTT:null=手动 commit 模式(百晓道人调研 2026-11-26:官方原生 push-to-talk,仅首发音频前可设)
            modalities, qv, esc);
        ESP_LOGI(TAG, "session.update voice=%s modalities=%s", qv, tts_on_now ? "text+audio" : "text");
        if (sl >= QW_TXBUF_CAP) { failmsg = "配置帧溢出"; goto out; }
        if (ws_send_text(tls, txbuf) != 0) { failmsg = "配置发送失败"; goto out; }
        memset(&s_rs, 0, sizeof(s_rs));
    }

    // 2026-11-27 收发分家:配置帧发出后即起 TX 任务(音频仍待 ACTIVE),TLS 写路全归它。
    // 本任务自此只管 RX/事件,写拥塞不再冻结应答流。
    s_tx_tls = tls;
    if (xTaskCreate(qw_tx_task, "qwen_tx", 7168, NULL, 6, NULL) != pdPASS) {   // 2026-11-27 栈爆实证:mbedtls 加密路径+2560B帧组帧,4096 必溢(stack protection panic);单任务时代写路吃的是 qw_task 的 8192,对齐给足
        failmsg = "内存不足建TX任务"; s_tx_tls = NULL; goto out;
    }
    tx_spawned = true;
    const int64_t setup_deadline = esp_timer_get_time() + 5000000;

    esp_task_wdt_add(NULL);               // 2026-11-26 判官提示:qwen 任务亦注册,卷入锁死即收尸
    wdt_added = true;
    // 单盒案(2026-11-30 维护者拍板):dyn 1024 只聚合 s_reply 原文,只占会话期堆,待机零代价。
    // 守卫放宽(1024 小块在碎堆易成活;实测握手后 maxblk≈9216 远高于门槛);
    // 不满足即静态 512 兜底=旧行为,零风险降级。
    char *disp = NULL;
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= QW_REPLY_DYN + 4096 &&
        heap_caps_get_free_size(MALLOC_CAP_8BIT) >= 12288)
        disp = malloc(QW_REPLY_DYN);
    if (disp) {
        s_reply = disp;
        s_reply[0] = 0;    // panicfix(2026-11-30):malloc 垃圾未清零,qw_open 的清空先于分配无效;
                            // strlen(dst) 扫垃圾得伪大 cur 有写穿风险——分配后必须即清
        s_reply_cap = QW_REPLY_DYN;
        ESP_LOGI(TAG, "reply dyn alloc ok 1024");
    } else {
        ESP_LOGW(TAG, "reply dyn alloc fail, fallback 512 free=%u maxblk=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        s_reply = s_reply_static;
        s_reply_cap = sizeof(s_reply_static);
    }
    while (!s_stop) {
        esp_task_wdt_reset();
        // TX 侧写死=会话死因,认领即出
        if (s_tx_fail) { failmsg = s_tx_fail; break; }
        const int64_t now_us = esp_timer_get_time();
        if (s_state == QW_CONNECTING && now_us >= setup_deadline) {
            failmsg = "会话配置超时";
            break;
        }
        if (s_state == QW_ACTIVE) {
            bool down = false, recording = false;
            ptt_snapshot(&down, &recording);
            const int pend = pend_get();
            if (!down && !recording && !s_responding && !s_playing &&
                !(pend & (QW_PEND_TURN | QW_PEND_CLEAR)) &&
                qw_idle_expired((uint32_t)(now_us / 1000), s_last_input_ms)) {
                ESP_LOGI(TAG, "idle 180s: close session");
                break;
            }
        }
        static int64_t last_hb;
        if (esp_timer_get_time() - last_hb > 5000000) {
            last_hb = esp_timer_get_time();
            ESP_LOGI(TAG, "sess hb free=%u maxblk=%u playing=%d",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                     (int)s_playing);
            // 轻量堆巡检(2026-11-30 panicfix):仅结构校验不耗内存,腐蚀钉时刻窗
            if (!heap_caps_check_integrity_all(false))
                ESP_LOGW(TAG, "HEAP CORRUPT at sess hb free=%u",
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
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
    if (s_stop) failmsg = NULL;                     // 用户收尸优先,勿报成死因
    // TX 收口:先置 stop 令其自退,join 后(TLS 写路再无并发)方可发 close+毁 context
    if (tx_spawned) {
        s_stop = true;
        while (s_tx_tls) vTaskDelay(pdMS_TO_TICKS(10));
        tx_spawned = false;
    }
    if (tls) {
        if (was_active && !failmsg && !s_tx_fail) ws_write_frame(tls, 0x8, NULL, 0);
#if CONFIG_LWIP_SO_LINGER
        if (was_active && (failmsg || s_tx_fail)) {
            int fd;
            const struct linger linger = { .l_onoff = 1, .l_linger = 0 };
            // Don't let undeliverable TCP data consume heap during reconnect.
            if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0 &&
                setsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)) != 0) {
                ESP_LOGW(TAG, "abortive close setup failed errno=%d", errno);
            }
        }
#endif
        esp_tls_conn_destroy(tls);
    }
    vTaskDelay(pdMS_TO_TICKS(60));        // 等 audio_task 摘钩子
    // 删序铁则:静态流环存储在 s_arena 内,须先 vStreamBufferDelete 再 free(arena),
    // 反序即 use-after-free
    if (s_play) { vStreamBufferDelete(s_play); s_play = NULL; }
    if (s_up)   { vStreamBufferDelete(s_up); s_up = NULL; }
    if (s_reply != s_reply_static) {
        free(s_reply);
        s_reply = s_reply_static;
        s_reply_cap = sizeof(s_reply_static);
    }
    free(s_arena); s_arena = NULL;
    portENTER_CRITICAL(&s_ptt_mux);
    const bool interrupted = s_ptt.recording || s_ptt_end == QW_PTT_SUBMIT ||
                             (pend_get() & QW_PEND_TURN);
    portEXIT_CRITICAL(&s_ptt_mux);
    s_responding = false; s_playing = false;
    ptt_reset();
    pend_reset();
    if (failmsg) {
        ESP_LOGW(TAG, "session fail: %s free=%u maxblk=%u", failmsg,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        demo_stream_ds_notify(0, failmsg);
        demo_stream_ds_notify(3, interrupted ? "本句发送中断，请重说" : failmsg);
    } else {
        demo_stream_ds_notify(0, "Qwen会话已关");
    }
    s_state = QW_IDLE;                    // 通知先落地,新会话不可抢写这一句结果
    vTaskDelete(NULL);
}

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
    char k[256] = "";
    prov_get("qkey", k, sizeof(k));
    snprintf(s_auth, sizeof(s_auth), "Bearer %s", k);
    snprintf(s_host, sizeof(s_host), "cn-beijing.maas.qianwenaiapi.com");   // 千问云无空间ID,域名固定
    s_stop = false; s_tx_fail = NULL; s_tx_tls = NULL; pend_reset(); s_pong_len = 0;
    ptt_reset();
    memset(&s_rx, 0, sizeof(s_rx));          // 新 TCP 流帧边界重起,残态勿入新会话
    s_aud_stream_on = false; s_play_primed = false;
    s_suppress = false;
    s_turn_gen = 0; s_create_gen = 0; s_turn_wait = false;
    s_resp_open = false; s_resp_gen = 0; s_resp_id[0] = 0; s_reply[0] = 0; s_reply_saved = false;
    s_state = QW_CONNECTING;
    demo_stream_msg_clear();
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
    ptt_reset();
}

// ── audio_task 钩子:会话期每 20ms 调。mic 恒按 16k 供给(会话期 codec 锁 16k);
// cur_sr 非 16k(切换瞬间)时本拍丢弃,防错率音进上行 ──
bool qw_audio_tick(const int16_t *mic, size_t bytes, uint32_t cur_sr) {
    if (s_state != QW_ACTIVE || s_stop || !s_up) return false;
    const int64_t now = esp_timer_get_time();
    const bool valid_mic = mic && bytes && cur_sr == 16000;
    portENTER_CRITICAL(&s_ptt_mux);
    const qw_ptt_end_t end = qw_ptt_expire(&s_ptt, now);
    ptt_end(s_ptt_end != QW_PTT_NONE ? s_ptt_end : end);
    s_ptt_end = QW_PTT_NONE;
    const int pend = pend_get();
    if (valid_mic && !(pend & (QW_PEND_TURN | QW_PEND_CLEAR))) qw_ptt_mic_ready(&s_ptt, now);
    const bool recording = s_ptt.recording;
    portEXIT_CRITICAL(&s_ptt_mux);

    s_playing = s_responding || (s_play && xStreamBufferBytesAvailable(s_play) > 0);
    if (!valid_mic || !recording) return true;
    size_t ob = (bytes < QW_UP_CHUNK ? bytes : QW_UP_CHUNK) & ~(size_t)1;
    if (ob && !(pend_get() & (QW_PEND_TURN | QW_PEND_CLEAR)) &&
        xStreamBufferSpacesAvailable(s_up) >= ob &&
        xStreamBufferSend(s_up, mic, ob, 0) == ob) {
        s_last_input_ms = (uint32_t)(now / 1000);
    }
    return true;
}

size_t qw_play_drain(uint8_t *dst, size_t cap) {
    if (!s_play || qw_play_muted()) return 0;
    size_t avail = xStreamBufferBytesAvailable(s_play);
    if (!s_play_primed) {
        if (s_responding && avail < 1920) return 0;   // 预填 60ms 再开播,避免首帧即欠载卡顿
        if (avail > 0) s_play_primed = true;
    }
    if (avail == 0) { s_play_primed = false; return 0; }
    size_t got = xStreamBufferReceive(s_play, dst, cap, 0);
    // 延时埋点:板端首帧实际出声(消费端首取非空,随后即写 I2S)
    if (got && s_lat_firstaud_us && !s_lat_voiced_us) {
        s_lat_voiced_us = esp_timer_get_time();
        if (!s_lat_voiced_logged) {
            s_lat_voiced_logged = true;
            ESP_LOGI(TAG, "lat first_voice+%lldms",
                     (long long)((s_lat_voiced_us - s_lat_submit_us) / 1000));
        }
    }
    return got;
}

#endif // CONFIG_QWEN_RT_ENABLED
