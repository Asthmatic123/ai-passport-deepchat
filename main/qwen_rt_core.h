// main/qwen_rt_core.h —— qwen_rt 的纯逻辑(无 ESP-IDF 依赖):base64 与 24k→16k 降采样。
// 抽出供 host 测试(tools/host_test_qwen_rt.c 直接 include),固件与测试共用同一份实现。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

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
    }
    return o;
}

// ── 24k→16k 降采样(3:2,跨块流式,相位累进法) ──
// 输入位置按 1.5 步进,pos 恒属 {0, 0.5, 1} 三相位循环;线性插值。
// shortcut: 无抗混叠低通,16k 语音带宽内可忽略;升级点=4 点 sinc,真机听出高频毛刺再换。
typedef struct { int16_t pend[3]; int npend; } qw_rs2_t;
// 更简单正确的做法:拼接 carry+in 为连续流后按 3 分组,组内出 2,组外残 0~2 入 carry。
// 因 3 与 2 互质、组头严格对齐样本流,不存在相位漂移。线性插值取组内三点加权。
static inline size_t qw_rs24_16(const int16_t *in, size_t nin, int16_t *out, size_t cap,
                                qw_rs2_t *s) {
    // 视图:pend[0..npend) + in[0..nin)
    size_t total = (size_t)s->npend + nin;
    size_t groups = total / 3;
    size_t o = 0;
    for (size_t g = 0; g < groups; g++) {
        int16_t x[3];
        for (int k = 0; k < 3; k++) {
            size_t j = g * 3 + k;
            x[k] = (j < (size_t)s->npend) ? s->pend[j] : in[j - s->npend];
        }
        if (o + 2 > cap) {
            // 输出满:未消费组整体转入 pend(含本组),丢音防堵
            size_t used = g * 3;
            size_t rem = total - used;
            for (size_t j = used; j < total && j - used < 3; j++)
                s->pend[j - used] = (j < (size_t)s->npend) ? s->pend[j] : in[j - s->npend];
            s->npend = (int)((rem < 3) ? rem : 3);
            return o;
        }
        out[o++] = x[0];
        out[o++] = (int16_t)(((int32_t)x[0] + 2 * (int32_t)x[1] + (int32_t)x[2]) / 4);
    }
    // 残部(0~2 样本)入 pend
    size_t used = groups * 3;
    int np = 0;
    for (size_t j = used; j < total; j++)
        s->pend[np++] = (j < (size_t)s->npend) ? s->pend[j] : in[j - s->npend];
    s->npend = np;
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
    uint8_t ctrl[125]; size_t ctrl_got;   // ping 载荷(回 pong 用)
} qw_ws_t;
// 返回:>0 完整文本/二进制消息长度,0=无完整帧(*would_block 置真=因读超时),-1=连接死。
static inline int qw_ws_recv(qw_ws_t *s,
                             int (*reader)(void *ctx, uint8_t *dst, size_t want),
                             int (*writer)(void *ctx, const uint8_t *src, size_t len),
                             void *ctx, char *buf, size_t cap, bool *would_block) {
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
            if (s->op == 0x1 || s->op == 0x2) s->mlen = 0;   // 新数据消息起点
            else if (s->op != 0x0 && s->op != 0x9 && s->op != 0xA) s->op = 0xF;  // 未知:吸收丢弃
            if (s->pl == 0) goto frame_done;
        }
        // ②载荷续收
        {
            size_t left = s->pl - s->pl_got;
            bool data = (s->op == 0x0 || s->op == 0x1 || s->op == 0x2);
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
            return len ? (int)len : 0;                  // 空消息按无数据
        }
    }
    return -1;                            // 帧风暴(256 步无一拍让出)
}
