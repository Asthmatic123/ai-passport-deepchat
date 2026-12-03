// tests/test_mimo_flash_ring.c —— flash jitter ring wrap/擦除/欠载 host 自测。
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "../main/mimo_flash_ring.h"

#define CAP 16384
#define SEC 4096
static uint8_t s_flash[CAP];
static bool s_dirty[CAP];
static unsigned s_erases;

static bool fe_erase(void *arg, uint32_t off) {
    (void)arg;
    assert(off % SEC == 0 && off + SEC <= CAP);
    memset(s_flash + off, 0xff, SEC);
    memset(s_dirty + off, 0, SEC);
    s_erases++;
    return true;
}
static bool fe_write(void *arg, uint32_t off, const uint8_t *data, size_t len) {
    (void)arg;
    assert(off + len <= CAP);
    for (size_t i = 0; i < len; i++) {
        assert(!s_dirty[off + i]);       // 未擦重写即模型失败
        s_flash[off + i] = data[i];
        s_dirty[off + i] = true;
    }
    return true;
}
static bool fe_read(void *arg, uint32_t off, uint8_t *dst, size_t len) {
    (void)arg;
    assert(off + len <= CAP);
    memcpy(dst, s_flash + off, len);
    return true;
}
static void ring_init(mimo_flash_ring_t *r) {
    memset(s_flash, 0, sizeof(s_flash));
    memset(s_dirty, 1, sizeof(s_dirty));   // 初始全脏:必须先擦
    s_erases = 0;
    mimo_fr_init(r, NULL, fe_erase, fe_write, fe_read, CAP, SEC);
}

int main(void) {
    mimo_flash_ring_t r;
    uint8_t in[9000], out[9000];
    for (size_t i = 0; i < sizeof(in); i++) in[i] = (uint8_t)(i * 37 + 11);
    ring_init(&r);

    // 跨 sector 写、按小块读回:顺序必须 bit-exact。
    assert(mimo_fr_write(&r, in, 6000) == 6000);
    assert(s_erases == 2);                 // 6000B 跨 sector0/1
    assert(mimo_fr_avail(&r) == 6000);
    memset(out, 0, sizeof(out));
    assert(mimo_fr_read(&r, out, 2500) == 2500);
    assert(!memcmp(out, in, 2500));
    assert(mimo_fr_avail(&r) == 3500);
    puts("sector crossing write/read: PASS");

    // usable capacity 必须少一个 erase sector;写满后不再接受新字节。
    ring_init(&r);
    size_t usable = CAP - SEC;
    assert(mimo_fr_write(&r, in, 9000) == 9000);
    assert(mimo_fr_write(&r, in, usable - 9000 + 100) == usable - 9000);
    assert(mimo_fr_space(&r) == 0);
    assert(mimo_fr_write(&r, in, 1) == 0);
    puts("sector-reserve full behavior: PASS");

    // 模型流交错写读,强制多轮物理 wrap;每次读出都与输入序列 bit-exact。
    ring_init(&r);
    static const struct { unsigned w, r; } STEPS[] = {
        {5000, 0}, {3000, 1000}, {7000, 2500}, {2500, 5000},
        {4000, 1000}, {6000, 7000}, {1500, 500}, {5000, 8000},
        {3000, 2000}, {7000, 6000}, {2000, 4000},
    };
    uint8_t stream[40000];
    for (size_t i = 0; i < sizeof(stream); i++) stream[i] = (uint8_t)(i * 73 + 19);
    size_t produced = 0, consumed = 0;
    for (unsigned si = 0; si < sizeof(STEPS) / sizeof(STEPS[0]); si++) {
        size_t wexp = STEPS[si].w;
        if (wexp > mimo_fr_space(&r)) wexp = mimo_fr_space(&r);
        assert(mimo_fr_write(&r, stream + produced, STEPS[si].w) == wexp);
        produced += wexp;
        size_t rexp = STEPS[si].r;
        if (rexp > mimo_fr_avail(&r)) rexp = mimo_fr_avail(&r);
        memset(out, 0, sizeof(out));
        assert(mimo_fr_read(&r, out, STEPS[si].r) == rexp);
        assert(!memcmp(out, stream + consumed, rexp));
        consumed += rexp;
    }
    assert(produced > CAP * 2);              // 确实多轮回绕
    assert(!r.io_error);
    puts("multi-wrap interleaved stream: PASS");

    // 欠载只读已有字节;读空后写奇数字节仍保序。
    ring_init(&r);
    assert(mimo_fr_read(&r, out, 100) == 0);
    assert(mimo_fr_write(&r, in, 1027) == 1027);
    assert(mimo_fr_read(&r, out, 2000) == 1027);
    assert(!memcmp(out, in, 1027));
    assert(mimo_fr_read(&r, out, 10) == 0);
    puts("underrun + odd byte count: PASS");
    puts("ALL MiMo flash ring checks PASS");
    return 0;
}
