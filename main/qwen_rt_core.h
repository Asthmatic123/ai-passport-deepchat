// main/qwen_rt_core.h —— qwen_rt 的纯逻辑(无 ESP-IDF 依赖):base64 与 24k→16k 降采样。
// 抽出供 host 测试(tools/host_test_qwen_rt.c 直接 include),固件与测试共用同一份实现。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define QW_PTT_RELEASE_US 250000
#define QW_PTT_MIN_US 300000
#define QW_IDLE_MS 180000u
typedef struct { bool down; bool recording; bool released; int64_t started; int64_t released_at; } qw_ptt_t;
typedef enum { QW_PTT_NONE, QW_PTT_CLEAR, QW_PTT_SUBMIT } qw_ptt_end_t;
static inline qw_ptt_end_t qw_ptt_expire(qw_ptt_t *p, int64_t now) {
    if (!p->released || now - p->released_at < QW_PTT_RELEASE_US) return QW_PTT_NONE;
    const bool submit = p->released_at - p->started >= QW_PTT_MIN_US;
    *p = (qw_ptt_t){0};
    return submit ? QW_PTT_SUBMIT : QW_PTT_CLEAR;
}
static inline qw_ptt_end_t qw_ptt_key(qw_ptt_t *p, bool down, int64_t now) {
    const qw_ptt_end_t end = qw_ptt_expire(p, now);
    if (p->down == down) return end;
    p->down = down;
    if (down) p->released = false;
    else if (p->recording) { p->released = true; p->released_at = now; }
    return end;
}
static inline void qw_ptt_mic_ready(qw_ptt_t *p, int64_t now) {
    if (p->down && !p->recording) { p->recording = true; p->started = now; }
}
static inline bool qw_idle_expired(uint32_t now_ms, uint32_t last_input_ms) {
    return now_ms - last_input_ms >= QW_IDLE_MS;
}

static inline size_t qw_uplink_chunk_bytes(size_t queued, size_t frame_bytes, bool flush_tail) {
    if (queued >= frame_bytes) return frame_bytes;
    return flush_tail ? queued : 0;
}

// 追加 UTF-8 文本且不劈字:容量不足时退回到最后一个完整码点边界。
// 返回追加后的总长度;dst 必须原本 NUL 结尾。
static inline size_t qw_text_append(char *dst, size_t cap, const char *src) {
    if (!dst || !cap || !src) return 0;
    size_t cur = strlen(dst);
    if (cur >= cap - 1) return cur;
    size_t n = strlen(src);
    size_t room = cap - 1 - cur;
    if (n > room) n = room;
    while (n && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;
    memcpy(dst + cur, src, n);
    dst[cur + n] = 0;
    return cur + n;
}

// ── base64(极小自写,省引组件) ──
static const char QW_B64T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static inline size_t qw_b64_enc(const uint8_t *in, size_t n, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 |
                     (i + 1 < n ? (uint32_t)in[i+1] << 8 : 0) |
                     (i + 2 < n ? (uint32_t)in[i+2] : 0);
        out[o++] = QW_B64T[(v >> 18) & 63];
        out[o++] = QW_B64T[(v >> 12) & 63];
        out[o++] = (i + 1 < n) ? QW_B64T[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < n) ? QW_B64T[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}
static inline int qw_b64v(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
// 流式解码:跨 chunk 余留经 st/acc 携带。返回写出字节数。
static inline size_t qw_b64_dec(const char *in, size_t n, uint8_t *out, size_t cap,
                                int *st, uint32_t *acc) {
    size_t o = 0;
    int pad = 0;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '=') { pad++; continue; }
        int v = qw_b64v(in[i]);
        if (v < 0) continue;              // 杂字符跳过(容错)
        *acc = (*acc << 6) | (uint32_t)v;
        (*st)++;
        if (*st == 4) {
            if (o + 3 <= cap) {
                out[o++] = (uint8_t)(*acc >> 16);
                out[o++] = (uint8_t)(*acc >> 8);
                out[o++] = (uint8_t)*acc;
            }
            *st = 0; *acc = 0;
        }
    }
    // '=' 补齐声明的尾组残字符:2 字符=1 字节,3 字符=2 字节
    if (pad && *st >= 2 && o < cap) {
        int valid = *st;
        uint32_t a = *acc << (6 * (4 - valid));    // 左对齐到 24 位
        out[o++] = (uint8_t)(a >> 16);
        if (valid >= 3 && o < cap) out[o++] = (uint8_t)(a >> 8);
        *st = 0; *acc = 0;
    }
    return o;
}

// ── 24k→16k 降采样(3:2,跨块流式,49 阶 FIR 抗混叠) ──
// 2026-11-26 音质案根修:原三点加权无低通,24k 源 8-12kHz 折叠回低频成糊。
// 首版 17 阶 FIR 两虫:①H1 系-0.5样本错位(应+1.5 分数延迟),输出对时距抖动,
// 单音输入折出镜像杂散(5500Hz→2500Hz 巨峰,维护者所闻「更尖锐杂音」正根);
// ②17 阶过渡带太宽,6.5-7kHz 只压 5-12dB,混叠未除根。今改 49 阶(fc 6.5kHz):
// 6kHz 混叠 2.3%、9k 全压、通带 5k 内 -0.1dB。H1 经 python 分数延迟 sinc
// (delay=+1.5)正确生成。成本 16k×49 乘加/秒≈0.6% CPU。
typedef struct { int16_t ring[128]; uint32_t end; uint32_t next; } qw_rs2_t;
// ring:全局样本流环形缓存(128 深 > 窗宽 49 + 单块增量 + 前瞻 25),end=下一写入
// 全局号,next=下一待组头全局号(恒 3 倍数相位)。全局号 g 取 ring[g & 127]。
#define QW_FIR_TAPS 49
#define QW_FIR_HALF 24
static const int16_t QW_FIR_H0[QW_FIR_TAPS] = { 0,1,-1,-7,7,19,-27,-35,73,46,-159,-29,296,-50,-484,246,711,-638,-951,1386,1164,-3015,-1312,10268,17749,10268,-1312,-3015,1164,1386,-951,-638,711,246,-484,-50,296,-29,-159,46,73,-35,-27,19,7,-7,-1,1,0 };
static const int16_t QW_FIR_H1[QW_FIR_TAPS] = { 0,-1,2,4,-12,-7,35,4,-79,22,143,-90,-222,228,292,-466,-311,831,213,-1362,113,2168,-946,-3775,3925,15822,15492,3683,-3395,-815,1787,89,-1025,153,567,-201,-285,169,124,-112,-42,61,8,-27,1,8,-1,-1,0 };

static inline int16_t qw_fir_dot(const int16_t *x, const int16_t *h) {
    int32_t acc = 0;
    for (int i = 0; i < QW_FIR_TAPS; i++) acc += (int32_t)x[i] * h[i];
    acc = (acc + 16384) >> 15;
    if (acc > 32767) acc = 32767;
    if (acc < -32768) acc = -32768;
    return (int16_t)acc;
}

static inline size_t qw_rs24_16(const int16_t *in, size_t nin, int16_t *out, size_t cap,
                                qw_rs2_t *s) {
    // 环形全局坐标,跨块错位虫从根消。边追加边消费:每写一样本即尽力出组,
    // 未读跨度 end-next 恒 ≤ ~28(+回看 24 < 128 环深),单块再大亦不绕环自覆。
    // 窗 [next-24, next+24] 全按全局号取环,越流界(负号或未到)补零。
    // 前瞻门:窗右沿 next+24 >= end 则停等下块——与整块一次喂逐比特一致(host oracle 实证)。
    size_t o = 0;
    int16_t win[QW_FIR_TAPS];
    for (size_t i = 0; i < nin; i++) {
        s->ring[s->end & 127] = in[i];
        s->end++;
        while (o + 2 <= cap && (uint32_t)(s->next + QW_FIR_HALF) < s->end) {
            for (int k = 0; k < QW_FIR_TAPS; k++) {
                int64_t gpos = (int64_t)s->next - QW_FIR_HALF + k;
                win[k] = (gpos >= 0 && (uint32_t)gpos < s->end) ? s->ring[(uint32_t)gpos & 127] : 0;
            }
            out[o++] = qw_fir_dot(win, QW_FIR_H0);
            out[o++] = qw_fir_dot(win, QW_FIR_H1);
            s->next += 3;
        }
    }
    return o;
}

// ── mic 16k 门控帧:播报期全零,静默期直通。pure 供测试 ──
static inline void qw_gate_frame(int16_t *pcm, size_t nsamples, int gated) {
    if (gated) memset(pcm, 0, nsamples * 2);
}

// ── WS 接收重组状态机(纯逻辑,无 ESP 依赖;读写经回调注入) ──
// 跨拍续收:读超时(reader 回 0)可在帧中任何位置发生,进度全存 state,断点续收不丢残片。
// buf 满则截断吸收(读完但丢)。ping 自动经 writer 回 pong;pong/未知帧吸收丢弃;close/超长帧=-1。
// reader 约定:>0 实收字节,0=会阻塞(无数据),<0=连接死。writer 约定:0 成,非 0 败。
typedef struct {
    uint8_t hdr[10];                      // 帧头(2 基+至多 8 扩展长)
    int hdr_need, hdr_got;
    bool fin; uint8_t op;
    size_t pl, pl_got;                    // 本帧载荷总长/已收
    size_t mlen;                          // 本消息已入 buf 字节(跨分片)
    bool streamed;                        // 本消息已触发流式分块回调
    uint8_t ctrl[125]; size_t ctrl_got;   // ping 载荷(回 pong 用)
} qw_ws_t;
// 返回:>0 完整文本/二进制消息长度,0=无完整帧(*would_block 置真=因读超时)或已由 on_body 流式消费,-1=连接死。
static inline int qw_ws_recv_ex(qw_ws_t *s,
                                int (*reader)(void *ctx, uint8_t *dst, size_t want),
                                int (*writer)(void *ctx, const uint8_t *src, size_t len),
                                void *ctx, char *buf, size_t cap, bool *would_block,
                                void (*on_body)(void *cb_ctx, const char *buf, size_t len, bool final),
                                void *cb_ctx) {
    *would_block = false;
    for (int steps = 0; steps < 256; steps++) {
        // ①帧头未齐:逐段续收
        if (s->hdr_need == 0) s->hdr_need = 2;
        if (s->hdr_got < s->hdr_need) {
            int n = reader(ctx, s->hdr + s->hdr_got, (size_t)(s->hdr_need - s->hdr_got));
            if (n == 0) { *would_block = true; return 0; }
            if (n < 0) return -1;
            s->hdr_got += n;
            if (s->hdr_got < s->hdr_need) continue;
            if (s->hdr_need == 2) {       // 基础头齐:定扩展长
                size_t c7 = s->hdr[1] & 0x7F;
                if (c7 == 126)      { s->hdr_need = 4;  continue; }
                else if (c7 == 127) { s->hdr_need = 10; continue; }
            }
            // 头齐:落定帧参数
            s->fin = s->hdr[0] & 0x80;
            s->op  = s->hdr[0] & 0x0F;
            size_t c7 = s->hdr[1] & 0x7F;
            if (c7 < 126)       s->pl = c7;
            else if (c7 == 126) s->pl = ((size_t)s->hdr[2] << 8) | s->hdr[3];
            else {
                s->pl = 0;
                for (int i = 4; i < 10; i++) s->pl = (s->pl << 8) | s->hdr[i];
                if (s->pl > 0xFFFF) return -1;    // 超 64KB 单帧不接待
            }
            s->pl_got = 0;
            s->ctrl_got = 0;
            if (s->op == 0x8) return -1;           // close
            if (s->op == 0x1 || s->op == 0x2) { s->mlen = 0; s->streamed = false; }   // 新数据消息起点
            else if (s->op != 0x0 && s->op != 0x9 && s->op != 0xA) s->op = 0xF;  // 未知:吸收丢弃
            if (s->pl == 0) goto frame_done;
        }
        // ②载荷续收
        {
            size_t left = s->pl - s->pl_got;
            bool data = (s->op == 0x0 || s->op == 0x1 || s->op == 0x2);
            if (data && on_body && s->mlen >= cap - 1) {
                buf[s->mlen] = 0;
                on_body(cb_ctx, buf, s->mlen, false);
                s->mlen = 0;
                s->streamed = true;
            }
            size_t room = data && s->mlen < cap - 1 ? cap - 1 - s->mlen : 0;
            uint8_t dump[256];
            uint8_t *dst = dump;
            size_t want = left < sizeof(dump) ? left : sizeof(dump);
            if (data && room) {
                dst = (uint8_t *)buf + s->mlen;
                want = left < room ? left : room;
                if (want > 1024) want = 1024;
            }
            int n = reader(ctx, dst, want);
            if (n == 0) { *would_block = true; return 0; }
            if (n < 0) return -1;
            s->pl_got += (size_t)n;
            if (data && room) s->mlen += (size_t)n;
            else if (s->op == 0x9 && s->ctrl_got + (size_t)n <= sizeof(s->ctrl)) {
                memcpy(s->ctrl + s->ctrl_got, dst, (size_t)n);   // ping 体回收
                s->ctrl_got += (size_t)n;
            }
            if (s->pl_got < s->pl) continue;
        }
frame_done:
        // ③帧毕
        if (s->op == 0x9 && writer) writer(ctx, s->ctrl, s->ctrl_got);   // ping→pong
        bool fin = s->fin;
        bool data_fin = (s->op == 0x0 || s->op == 0x1 || s->op == 0x2);
        s->hdr_need = 0; s->hdr_got = 0;                // 复位待下一帧头
        if (data_fin && fin) {
            size_t len = s->mlen;
            buf[len] = 0;
            s->mlen = 0;
            if (s->streamed) {
                s->streamed = false;
                if (on_body) on_body(cb_ctx, buf, len, true);
                return 0;
            }
            return len ? (int)len : 0;                  // 空消息按无数据
        }
    }
    return -1;                            // 帧风暴(256 步无一拍让出)
}
static inline int qw_ws_recv(qw_ws_t *s,
                             int (*reader)(void *ctx, uint8_t *dst, size_t want),
                             int (*writer)(void *ctx, const uint8_t *src, size_t len),
                             void *ctx, char *buf, size_t cap, bool *would_block) {
    return qw_ws_recv_ex(s, reader, writer, ctx, buf, cap, would_block, NULL, NULL);
}
