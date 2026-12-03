// tests/test_mimo_playback_sim.c —— item76 三轮:复现「播 ~1s 后永久静音」状态机。
// 真凶不在 ring,也不在采样率,而在 gate:v2 的 128ms 小环 gate≈96ms,v3 环放大到 384KB 后
// gate 跟着放大到 1s。于是一旦网络句间空隙把 avail 打到 0,重开门要再攒满 1s;若其后每片
// 都 < 1s(服务端边合成边发),门永远不开 → 听起来就是「播几个字就整句无声」。
// 本测试用真实 ring + gate 跑「先 1s、再 0.5s、再 0.5s」的爆发式投放:旧 gate 后半段全静音。
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "../main/mimo_flash_ring.h"
#include "../main/mimo_play_gate.h"

#define CAP 16384u
#define SEC 4096u
#define GATE 12000u          // 250ms@24k:只为起播消抖,不再随环容量放大
static uint8_t s_flash[CAP];
static bool fe_erase(void *a, uint32_t o) { (void)a; memset(s_flash + o, 0xff, SEC); return true; }
static bool fe_write(void *a, uint32_t o, const uint8_t *d, size_t n) { (void)a; memcpy(s_flash + o, d, n); return true; }
static bool fe_read(void *a, uint32_t o, uint8_t *d, size_t n) { (void)a; memcpy(d, s_flash + o, n); return true; }

// 一次「网络片到达」:写进 ring,然后按 20ms 一档把能播的都播掉(100% 消费,无重采样)。
// 返回本轮实际播出的字节;*gap 记录连续空转档数(测「中途静音」)。
static size_t feed_then_drain(mimo_flash_ring_t *r, mimo_play_gate_t *g,
                              const uint8_t *src, size_t len, int *gap) {
    size_t w = mimo_fr_write(r, src, len);
    assert(w == len);
    size_t played = 0;
    for (int tick = 0; tick < 200 && mimo_fr_avail(r); tick++) {
        size_t avail = mimo_fr_avail(r);
        if (!mimo_play_gate_allow(g, avail)) { (*gap)++; continue; }
        uint8_t tmp[960];              // 20ms@24k = 960B
        size_t n = avail < sizeof(tmp) ? avail : sizeof(tmp);
        size_t got = mimo_fr_read(r, tmp, n);
        played += got;
        *gap = 0;
    }
    // 环空后 audio_task 仍每 20ms 调一次 drain(垫静音)。这一拍会把旧 gate 的 primed 打掉。
    if (mimo_fr_avail(r) == 0) { (void)mimo_play_gate_allow(g, 0); (*gap)++; }
    return played;
}

int main(void) {
    memset(s_flash, 0xff, sizeof(s_flash));
    static uint8_t src[48000];
    for (size_t i = 0; i < sizeof(src); i++) src[i] = (uint8_t)(i * 7 + 3);

    mimo_flash_ring_t r;
    mimo_play_gate_t g;
    mimo_fr_init(&r, NULL, fe_erase, fe_write, fe_read, CAP, SEC);
    mimo_play_gate_init(&g, GATE);

    int gap = 0;
    size_t total = 0;
    // B1=1s:起播,把 250ms 门槛填满并放行。
    total += feed_then_drain(&r, &g, src, 12000, &gap);
    // 播放到环空(网络断档),gate 必须还能在下一片到达时立刻续播。
    while (mimo_fr_avail(&r)) { uint8_t t[960]; total += mimo_fr_read(&r, t, sizeof(t)); }
    assert(mimo_fr_avail(&r) == 0);

    // B2=0.5s(6000B)。bug:旧 gate 欠载后 primed=false,要再攒满 GATE(12000)才放行,
    // 6000B 永远放不出来 → 静音。修正后:只要起播过,avail>0 即放行。
    gap = 0;
    size_t b2 = feed_then_drain(&r, &g, src, 6000, &gap);
    printf("B2 refill 6000B -> played %zuB (expect 6000)\n", b2);
    assert(b2 == 6000);              // 旧 gate 此处得 0,复现「永久静音」

    // 同一轮里再补 B3=0.5s,仍须即到即播,不得返回静音。
    gap = 0;
    size_t b3 = feed_then_drain(&r, &g, src, 6000, &gap);
    assert(b3 == 6000);

    // upstream_done 后余量无论多少都播干(末片 < 一格)。
    g.upstream_done = true;
    size_t tail = mimo_fr_write(&r, src, 1234);
    assert(tail == 1234);
    size_t got = 0;
    while (mimo_fr_avail(&r)) {
        uint8_t t[960];
        if (!mimo_play_gate_allow(&g, mimo_fr_avail(&r))) break;
        got += mimo_fr_read(&r, t, sizeof(t));
    }
    assert(got == 1234);
    total += b2 + b3 + got;
    assert(total == 12000 + 6000 + 6000 + 1234);
    puts("burst refill keeps playing (no permanent silence): PASS");

    // ring wrap:多于容量反复写读,字节序不能错(承接 flash ring 自测)。
    for (int round = 0; round < 8; round++) {
        uint8_t in[3000], out[3000];
        for (size_t i = 0; i < sizeof(in); i++) in[i] = (uint8_t)(round * 31 + i);
        size_t w = mimo_fr_write(&r, in, sizeof(in));
        assert(w == sizeof(in));
        assert(mimo_fr_read(&r, out, sizeof(out)) == sizeof(out));
        assert(!memcmp(in, out, sizeof(in)));
    }
    assert(!r.io_error);
    puts("wrap write/read under gate: PASS");
    puts("ALL MiMo playback sim checks PASS");
    return 0;
}
