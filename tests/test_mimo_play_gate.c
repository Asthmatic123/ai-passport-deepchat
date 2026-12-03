#include "mimo_play_gate.h"
#include <assert.h>
#include <stdio.h>

// item76 三轮:gate 只管起播,欠载后不得重新攒大 gate(否则句间空隙=整段静音)。
int main(void) {
    mimo_play_gate_t g;
    mimo_play_gate_init(&g, 100);
    assert(!mimo_play_gate_allow(&g, 0));
    assert(!mimo_play_gate_allow(&g, 99));
    assert(!g.primed);
    assert(mimo_play_gate_allow(&g, 100));      // 攒够门槛,起播
    assert(g.primed);
    assert(mimo_play_gate_allow(&g, 1));
    assert(!mimo_play_gate_allow(&g, 0));       // 欠载:本拍垫静音
    assert(g.primed);                           // 但不退回未起播态
    assert(mimo_play_gate_allow(&g, 50));       // 来一点就续播,不再等满 100
    assert(mimo_play_gate_allow(&g, 1));
    g.upstream_done = true;
    mimo_play_gate_init(&g, 100);
    g.upstream_done = true;
    assert(mimo_play_gate_allow(&g, 1));
    assert(!mimo_play_gate_allow(&g, 0));
    puts("mimo play gate tests: PASS");
    return 0;
}
