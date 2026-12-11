#pragma once

#include <stdbool.h>
#include <stddef.h>

// item76:MiMo 播放预缓冲/欠载续播纯逻辑。开闸前先攒 gate 字节;起播后欠载只垫静音,
// 来一帧就续播(不再重攒大 gate,否则句间空隙会被放大成整段静音)。
typedef struct {
    size_t gate;
    bool primed;
    bool upstream_done;
} mimo_play_gate_t;

static inline void mimo_play_gate_init(mimo_play_gate_t *g, size_t gate) {
    g->gate = gate;
    g->primed = false;
    g->upstream_done = false;
}

// 返回 true 表示本轮可从播放环取数。upstream_done 后余量无论多少都放行。
static inline bool mimo_play_gate_allow(mimo_play_gate_t *g, size_t avail) {
    if (g->upstream_done) return avail > 0;
    // 只对「起播」要求攒够 gate;一旦起播过,欠载后不再重攒大 gate。
    // item76 三轮:v2 小环 gate≈96ms 无妨;v3 环放大后若仍按 1s 重攒,
    // 任何句间空隙都会变成 1s 静音,服务端边合成边发时后半句永远等不到门开。
    // 欠载由 audio_task 的 20ms 数字静音垫兜底,来一帧就续播。
    if (!g->primed) {
        if (avail < g->gate) return false;
        g->primed = true;
    }
    return avail > 0;
}
