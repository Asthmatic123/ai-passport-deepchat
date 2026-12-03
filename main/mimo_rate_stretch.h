// main/mimo_rate_stretch.h —— 24k→24k 输出、0.96x 输入推进的线性插值拉伸(纯逻辑)。
// 每 25 个输出样本只消耗 24 个输入样本:消费速率=96%,pitch 同步略低,硬件仍跑 24k。
#ifndef MIMO_RATE_STRETCH_H
#define MIMO_RATE_STRETCH_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int16_t cur, next;
    uint8_t phase;     // 0..24,cur→next 的 1/25 分数相位
    bool have_cur;
    bool have_next;
} mimo_stretch_t;

static inline void mimo_stretch_init(mimo_stretch_t *s) {
    s->cur = s->next = 0;
    s->phase = 0;
    s->have_cur = s->have_next = false;
}

// 流式喂一个 s16 输入样本。返回值表示是否收进状态(满时调用方应先取输出)。
static inline bool mimo_stretch_push(mimo_stretch_t *s, int16_t x) {
    if (!s->have_cur) {
        s->cur = x;
        s->have_cur = true;
        return true;
    }
    if (!s->have_next) {
        s->next = x;
        s->have_next = true;
        return true;
    }
    return false;
}

static inline bool mimo_stretch_ready(const mimo_stretch_t *s) {
    return s->have_cur && s->have_next;
}

// 取一个输出样本。相位步进 24/25;跨过输入点后 next 提升为 cur,等待调用方补下一个输入。
static inline bool mimo_stretch_pop(mimo_stretch_t *s, int16_t *out) {
    if (!mimo_stretch_ready(s)) return false;
    int32_t c = s->cur, n = s->next;
    *out = (int16_t)(c + ((n - c) * (int32_t)s->phase) / 25);
    s->phase += 24;
    if (s->phase >= 25) {
        s->phase -= 25;
        s->cur = s->next;
        s->have_cur = true;
        s->have_next = false;
    }
    return true;
}

#endif // MIMO_RATE_STRETCH_H
