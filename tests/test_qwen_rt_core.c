// tests/test_qwen_rt_core.c —— qwen_rt_core.h 纯逻辑 host 测试:base64 与 24k→16k 降采样。
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "qwen_rt_core.h"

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
    printf("test_qwen_rt_core PASS\n");
    return 0;
}
