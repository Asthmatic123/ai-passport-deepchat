// tests/test_mimo_rate_stretch.c —— 0.96x 线性插值拉伸 host 自测。
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include "../main/mimo_rate_stretch.h"

int main(void) {
    mimo_stretch_t s;
    mimo_stretch_init(&s);
    // 斜坡 input[i]=i*250。输出位置每步前进0.96个输入样本,前几点精确为240倍数。
    for (int i = 0; i < 25; i++) assert(mimo_stretch_push(&s, (int16_t)(i * 250)) || i >= 2);
    // push 前两个后状态满;必须边取边喂。重做流式喂取,验证相位数学。
    mimo_stretch_init(&s);
    int in_i = 0, out_i = 0;
    int16_t outs[30];
    while (out_i < 25) {
        if (!mimo_stretch_ready(&s) && in_i < 25) {
            assert(mimo_stretch_push(&s, (int16_t)(in_i * 250)));
            in_i++;
            continue;
        }
        int16_t y;
        assert(mimo_stretch_pop(&s, &y));
        outs[out_i++] = y;
    }
    assert(in_i == 25);                  // 末点 lookahead;稳态每 25 输出只前进 24 个输入位置
    for (int i = 0; i < 12; i++) assert(outs[i] == (int16_t)(i * 240));
    assert(outs[0] == 0 && outs[1] == 240 && outs[2] == 480 && outs[3] == 720);
    puts("0.96 ratio + linear phase: PASS");

    // 负摆幅插值不溢出、相位跨样本连续。
    mimo_stretch_init(&s);
    assert(mimo_stretch_push(&s, 1000));
    assert(mimo_stretch_push(&s, -1000));
    int16_t y;
    assert(mimo_stretch_pop(&s, &y) && y == 1000);
    assert(mimo_stretch_pop(&s, &y) && y == -920);   // 1000 + (-2000)*24/25
    assert(!mimo_stretch_ready(&s));
    assert(mimo_stretch_push(&s, 2000));
    assert(mimo_stretch_pop(&s, &y) && y == 1760);   // 跨点后相位23:-1000+3000*23/25
    puts("signed interpolation crossing: PASS");

    // 长流:2000 个输出应只推进约 1920 个输入位置(0.96)。
    mimo_stretch_init(&s);
    int fed = 0, outn = 0;
    int16_t yy;
    while (outn < 2000) {
        if (mimo_stretch_pop(&s, &yy)) { outn++; continue; }
        assert(mimo_stretch_push(&s, (int16_t)((fed * 37) % 2000 - 1000)));
        fed++;
    }
    assert(fed >= 1915 && fed <= 1930);   // 0.96x ±lookahead
    printf("long-run ratio: fed=%d out=%d\n", fed, outn);

    // INT16 极值插值不溢出、单调。
    mimo_stretch_init(&s);
    assert(mimo_stretch_push(&s, -32768));
    assert(mimo_stretch_push(&s, 32767));
    assert(mimo_stretch_pop(&s, &yy) && yy == -32768);
    assert(mimo_stretch_pop(&s, &yy) && yy > -32768 && yy < 32767);
    puts("int16 extremes: PASS");
    puts("ALL MiMo rate stretch checks PASS");
    return 0;
}
