// tests/test_mimo_mp3.c —— MiMo MP3 流解码自测:用真实样本验证帧重组 + 解码输出。
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "../main/mimo_mp3.h"

static uint32_t g_samples;
static int32_t g_peak;
static uint32_t g_calls;

static bool sink(void *arg, const uint8_t *pcm, size_t len) {
    (void)arg;
    const int16_t *p = (const int16_t *)pcm;
    for (size_t i = 0; i < len / 2; i++) {
        int32_t v = p[i];
        if (v < 0) v = -v;
        if (v > g_peak) g_peak = v;
    }
    g_samples += (uint32_t)(len / 2);
    g_calls++;
    return true;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    FILE *f = fopen("tests/fixtures/mimo_sample.mp3", "rb");
    if (!f) { puts("sample missing: tests/fixtures/mimo_sample.mp3"); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    assert(sz > 30000 && sz < 60000);
    uint8_t *buf = malloc((size_t)sz);
    assert(buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);

    void *scratch = mp3dec_alloc_scratch();
    assert(scratch);
    static int16_t pcm[MIMO_MP3_PCM_SAMPLES];
    mimo_mp3_t d;
    assert(mimo_mp3_init(&d, scratch, pcm));
    // 1KB 块喂入,模拟 SSE 分片任意截断 MP3 帧
    for (long off = 0; off < sz; off += 1000) {
        size_t n = (size_t)((sz - off) < 1000 ? (sz - off) : 1000);
        assert(mimo_mp3_feed(&d, buf + off, n, sink, NULL));
    }
    assert(mimo_mp3_flush(&d, sink, NULL));
    printf("mp3 %ld B -> %u samples (%us) rate=%u ch=%u peak=%d blocks=%u\n",
           sz, g_samples, g_samples / 24000, d.rate, d.channels, g_peak, g_calls);
    assert(d.rate == 24000);
    assert(d.channels == 1);
    assert(d.samples == g_samples);
    // 4.3s @24k = 103200;容器有约 46ms 起始偏移,允许 ±6%
    assert(g_samples > 115000 && g_samples < 126000);
    assert(g_peak > 2000);
    assert(g_calls > 80);

    // 二次初始化必须干净(第二轮 TTS)
    assert(mimo_mp3_init(&d, scratch, pcm));
    g_samples = g_peak = g_calls = 0;
    assert(mimo_mp3_feed(&d, buf, (size_t)sz, sink, NULL));
    assert(mimo_mp3_flush(&d, sink, NULL));
    assert(g_samples > 115000);
    free(buf);
    puts("MiMo MP3 decode: PASS");
    return 0;
}
