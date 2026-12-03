// tests/test_mimo_stream_parse.c —— MiMo TTS PCM SSE/base64 纯逻辑 host 自测。
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "../main/mimo_stream_parse.h"

static uint8_t s_cap[16384]; static size_t s_caplen;
static bool cap_sink(void *arg, const uint8_t *pcm, size_t len) {
    (void)arg; assert(len <= 512); assert(s_caplen + len <= sizeof(s_cap));
    memcpy(s_cap + s_caplen, pcm, len); s_caplen += len; return true;
}
static void reset_cap(void) { s_caplen = 0; memset(s_cap, 0, sizeof(s_cap)); }
static size_t b64enc(const uint8_t *in, size_t len, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t x = (uint32_t)in[i] << 16; int rem = (int)(len - i);
        if (rem > 1) x |= (uint32_t)in[i + 1] << 8;
        if (rem > 2) x |= in[i + 2];
        out[o++] = T[(x >> 18) & 63]; out[o++] = T[(x >> 12) & 63];
        out[o++] = rem > 1 ? T[(x >> 6) & 63] : '='; out[o++] = rem > 2 ? T[x & 63] : '=';
    }
    out[o] = 0; return o;
}
static void feed_bytes(mimo_sse_t *p, const char *s) {
    for (size_t i = 0; s[i]; i++) assert(mimo_sse_feed(p, s + i, 1));
}

int main(void) {
    uint8_t pcm1[769], pcm2[641];
    for (size_t i = 0; i < sizeof(pcm1); i++) pcm1[i] = (uint8_t)(i * 3 + 1);
    for (size_t i = 0; i < sizeof(pcm2); i++) pcm2[i] = (uint8_t)(0x80 + i * 5);
    char b1[1200], b2[1000];
    b64enc(pcm1, sizeof(pcm1), b1); b64enc(pcm2, sizeof(pcm2), b2);

    // 裸 PCM 单片:逐字节 TCP 切块,去掉 base64 padding 也可解。
    while (b1[0] && b1[strlen(b1) - 1] == '=') b1[strlen(b1) - 1] = 0;
    char sse[4096];
    snprintf(sse, sizeof(sse),
        "event: audio\r\n"
        "data: {\"choices\":[{\"delta\":{\"audio\":{\"format\":\"pcm\",\"data\":\"%s\"}}}]}\r\n"
        "data: [DONE]\r\n", b1);
    reset_cap(); mimo_sse_t p; mimo_sse_init(&p, cap_sink, NULL);
    feed_bytes(&p, sse); assert(mimo_sse_finish(&p));
    assert(p.done && !p.api_error && !p.parse_error);
    assert(p.pieces == 1 && p.pcm_bytes == sizeof(pcm1));
    assert(s_caplen == sizeof(pcm1) && !memcmp(s_cap, pcm1, sizeof(pcm1)));
    puts("pcm single chunk byte-split: PASS");

    // 两片裸 PCM 顺序拼接,空 audio/error:null 不干扰。
    snprintf(sse, sizeof(sse),
        "data: {\"choices\":[{\"delta\":{\"audio\":{\"data\":\"%s\"}}}]}\n"
        "data: {\"choices\":[{\"delta\":{\"audio\":{\"data\":\"\"}}],\"error\":null}\n"
        "data: {\"choices\":[{\"delta\":{\"audio\":{\"data\":\"%s\"}}}]}\n"
        "data: [DONE]\n", b1, b2);
    reset_cap(); mimo_sse_init(&p, cap_sink, NULL);
    assert(mimo_sse_feed(&p, sse, strlen(sse))); assert(mimo_sse_finish(&p));
    assert(p.done && p.pieces == 2 && p.pcm_bytes == sizeof(pcm1) + sizeof(pcm2));
    assert(s_caplen == sizeof(pcm1) + sizeof(pcm2));
    assert(!memcmp(s_cap, pcm1, sizeof(pcm1)));
    assert(!memcmp(s_cap + sizeof(pcm1), pcm2, sizeof(pcm2)));
    puts("pcm two chunks + empty/error-null: PASS");

    // 半行截断判 parse error;非 null error 判 api error。
    reset_cap(); mimo_sse_init(&p, cap_sink, NULL);
    const char *trunc = "data: {\"choices\":[{\"delta\":{\"audio\":{\"data\":\"AA";
    assert(mimo_sse_feed(&p, trunc, strlen(trunc)));
    assert(!mimo_sse_finish(&p) || p.parse_error);
    mimo_sse_init(&p, cap_sink, NULL);
    assert(mimo_sse_feed(&p, "data: {\"error\":{\"message\":\"bad\"}}\n", 40));
    assert(p.api_error);
    puts("truncated line + api error: PASS");
    puts("ALL MiMo pcm stream parse checks PASS");
    return 0;
}
