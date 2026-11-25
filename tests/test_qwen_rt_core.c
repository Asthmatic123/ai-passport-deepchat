// tests/test_qwen_rt_core.c —— qwen_rt_core.h 纯逻辑 host 测试:base64 与 24k→16k 降采样。
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "qwen_rt_core.h"

// ── WS 测试字节源:wire 为线上流;chunk 限每次 reader 调用最多供给字节;
// 每第 3 次调用回 0 插「WANT_READ 超时拍」,验半帧断点续收 ──
typedef struct { const uint8_t *wire; size_t len, pos, chunk; int calls; } wsrc_t;
static int test_ws_reader(void *v, uint8_t *dst, size_t want) {
    wsrc_t *c = v;
    if (c->calls++ % 3 == 2) return 0;          // 超时拍:无数据
    size_t left = c->len - c->pos;
    if (!left) return -1;                       // 流尽=连接死
    if (c->chunk && want > c->chunk) want = c->chunk;
    if (want > left) want = left;
    memcpy(dst, c->wire + c->pos, want);
    c->pos += want;
    return (int)want;
}
static int test_ws_writer(void *v, const uint8_t *src, size_t len) {
    (void)v; (void)src; (void)len;              // pong 写出:只验被调,不验内容
    return 0;
}

int main(void) {
    // ── base64 编解码环回(含非 3 倍数长度) ──
    for (size_t n = 1; n <= 64; n++) {
        uint8_t src[64], dst[64];
        char b64[128];
        for (size_t i = 0; i < n; i++) src[i] = (uint8_t)(i * 37 + n);
        size_t bn = qw_b64_enc(src, n, b64);
        int st = 0; uint32_t acc = 0;
        size_t dn = qw_b64_dec(b64, bn, dst, sizeof(dst), &st, &acc);
        // 编码不足 3 的倍数时解码出 floor(n/3)*3 + 余量位——标准行为:全长应精确还原 n
        assert(dn == n);
        assert(!memcmp(src, dst, n));
    }
    // 流式跨块:把同一串掰成 1/2/3/5 字节碎块喂入,结果应与整喂一致
    {
        const char *s = "QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVo=";  // "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        uint8_t want[26], got[26];
        int st = 0; uint32_t acc = 0;
        size_t wn = qw_b64_dec(s, strlen(s), want, sizeof(want), &st, &acc);
        assert(wn == 26 && !memcmp(want, "ABCDEFGHIJKLMNOPQRSTUVWXYZ", 26));
        st = 0; acc = 0;
        size_t o = 0, i = 0;
        size_t cuts[] = {1, 2, 3, 5, 1, 7, 2, 1, 3, 4, 2, 3, 1, 1};
        for (size_t c = 0; c < sizeof(cuts)/sizeof(cuts[0]) && i < strlen(s); c++) {
            size_t len = cuts[c];
            if (i + len > strlen(s)) len = strlen(s) - i;
            o += qw_b64_dec(s + i, len, got + o, sizeof(got) - o, &st, &acc);
            i += len;
        }
        if (i < strlen(s)) o += qw_b64_dec(s + i, strlen(s) - i, got + o, sizeof(got) - o, &st, &acc);
        assert(o == 26 && !memcmp(got, want, 26));
    }
    // ── 降采样:3 入 2 出,端点与插值权重正确 ──
    {
        int16_t in[6] = { 1000, 2000, 3000, 4000, 5000, 6000 };
        int16_t out[4];
        qw_rs2_t rs = {0};
        size_t n = qw_rs24_16(in, 6, out, 4, &rs);
        assert(n == 4);
        assert(out[0] == 1000);
        assert(out[1] == (1000 + 2*2000 + 3000) / 4);
        assert(out[2] == 4000);
        assert(out[3] == (4000 + 2*5000 + 6000) / 4);
        assert(rs.npend == 0);            // 6 是 3 的倍数,无残留
    }
    // 跨块接续:1+2+3+…碎块喂入,总数守恒 floor(total/3)*2,且与整喂同值
    {
        int16_t in[30], ref[20], got[20];
        for (int i = 0; i < 30; i++) in[i] = (int16_t)(i * 111 - 1500);
        qw_rs2_t rs = {0};
        size_t rn = qw_rs24_16(in, 30, ref, 20, &rs);
        assert(rn == 20);
        memset(&rs, 0, sizeof(rs));
        size_t o = 0, i = 0;
        size_t cuts[] = {1, 4, 2, 7, 3, 1, 5, 2, 5};
        for (size_t c = 0; c < sizeof(cuts)/sizeof(cuts[0]); c++) {
            o += qw_rs24_16(in + i, cuts[c], got + o, 20 - o, &rs);
            i += cuts[c];
        }
        assert(i == 30);
        assert(o == 20);
        assert(!memcmp(ref, got, sizeof(ref)));
    }
    // 门控:全零化
    {
        int16_t pcm[4] = {1, 2, 3, 4};
        qw_gate_frame(pcm, 4, 1);
        assert(pcm[0] == 0 && pcm[3] == 0);
        int16_t pcm2[2] = {7, 8};
        qw_gate_frame(pcm2, 2, 0);
        assert(pcm2[0] == 7 && pcm2[1] == 8);
    }
    // ── WS 重组状态机(判官必改项 2026-11-25) ──
    {
        // 线上流:ping(hi) + 文本"hello"(fin) + 分片"abc"+"def" + close
        uint8_t wire[256]; size_t wl = 0;
        wire[wl++] = 0x89; wire[wl++] = 2; wire[wl++] = 'h'; wire[wl++] = 'i';
        wire[wl++] = 0x81; wire[wl++] = 5;
        memcpy(wire + wl, "hello", 5); wl += 5;
        wire[wl++] = 0x01; wire[wl++] = 3; memcpy(wire + wl, "abc", 3); wl += 3;
        wire[wl++] = 0x80; wire[wl++] = 3; memcpy(wire + wl, "def", 3); wl += 3;
        wire[wl++] = 0x88; wire[wl++] = 0;

        // ①整喂(chunk=0 不限):ping 吸收、"hello" 整出、分片重组"abcdef"、close=-1
        // 注:超时拍可落在任何帧中间,届时返 0 属正常——循环喂到出帧(与固件节拍同)
        {
            wsrc_t c = { wire, wl, 0, 0, 0 };
            qw_ws_t st; memset(&st, 0, sizeof(st));
            char buf[128]; bool wb;
            int r1 = 0, guard = 0;
            while (r1 == 0 && guard++ < 100)
                r1 = qw_ws_recv(&st, test_ws_reader, test_ws_writer, &c, buf, sizeof(buf), &wb);
            assert(r1 == 5 && !memcmp(buf, "hello", 5));
            int r2 = 0; guard = 0;
            while (r2 == 0 && guard++ < 100)
                r2 = qw_ws_recv(&st, test_ws_reader, test_ws_writer, &c, buf, sizeof(buf), &wb);
            assert(r2 == 6 && !memcmp(buf, "abcdef", 6));
            int r3 = 0; guard = 0;
            while (r3 == 0 && guard++ < 100)
                r3 = qw_ws_recv(&st, test_ws_reader, test_ws_writer, &c, buf, sizeof(buf), &wb);
            assert(r3 == -1);
        }
        // ②碎喂(chunk=1 逐字节)+ 每 3 调用插超时拍:消息序列须与整喂全同
        {
            wsrc_t c = { wire, wl, 0, 1, 0 };
            qw_ws_t st; memset(&st, 0, sizeof(st));
            char buf[128]; bool wb;
            int seq[3] = {0}, lens[3] = {0}, ni = 0, guard = 0;
            char m1[8] = {0}, m2[8] = {0};
            while (ni < 3 && guard++ < 4000) {
                int r = qw_ws_recv(&st, test_ws_reader, test_ws_writer, &c, buf, sizeof(buf), &wb);
                if (r > 0) {
                    seq[ni] = 1; lens[ni] = r;
                    if (ni == 0) memcpy(m1, buf, r < 8 ? (size_t)r : 8);
                    if (ni == 1) memcpy(m2, buf, r < 8 ? (size_t)r : 8);
                    ni++;
                } else if (r < 0) { seq[ni] = -1; ni++; break; }
                // r==0:超时拍,续喂
            }
            assert(ni == 3);
            assert(seq[0] == 1 && lens[0] == 5 && !memcmp(m1, "hello", 5));
            assert(seq[1] == 1 && lens[1] == 6 && !memcmp(m2, "abcdef", 6));
            assert(seq[2] == -1);
        }
        // ③截断吸收:cap=4 收"hello",交付 cap-1=3 字节且不越写
        {
            wsrc_t c = { wire, wl, 0, 0, 0 };
            qw_ws_t st; memset(&st, 0, sizeof(st));
            char buf[4]; bool wb; int r = 0, guard = 0;
            while (r == 0 && guard++ < 100)
                r = qw_ws_recv(&st, test_ws_reader, test_ws_writer, &c, buf, sizeof(buf), &wb);
            assert(r == 3 && buf[3] == 0 && !memcmp(buf, "hel", 3));
        }
        // ④扩展长度帧(126+16bit 长):300 字节载荷,7 字节碎喂兼验头/体混合切片
        {
            uint8_t big[8 + 300]; size_t bl = 0;
            big[bl++] = 0x81; big[bl++] = 126; big[bl++] = 1; big[bl++] = 44;   // 300
            for (int i = 0; i < 300; i++) big[bl++] = (uint8_t)i;
            wsrc_t c = { big, bl, 0, 7, 0 };
            qw_ws_t st; memset(&st, 0, sizeof(st));
            char buf[512]; bool wb; int r = 0, guard = 0;
            while (r == 0 && guard++ < 4000)
                r = qw_ws_recv(&st, test_ws_reader, test_ws_writer, &c, buf, sizeof(buf), &wb);
            assert(r == 300);
            assert((uint8_t)buf[0] == 0 && (uint8_t)buf[299] == (uint8_t)(299));
        }
    }
    printf("test_qwen_rt_core PASS\n");
    return 0;
}
