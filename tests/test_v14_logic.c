// tests/test_v14_logic.c —— v1.4 纯逻辑 host 自测:
//   1) icon_rot 5 项轮转(item85 隐藏报纸入口后)
//   2) prov_news_int_min 钳制(10-1440,默认 120)
//   3) demo_playback_card_prev_page 页历史栈
//   4) v1.5.1 答话驻留/4s 自动翻/手动接管与连翻节奏
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

#define UI_FOC_VOLM 0
#define UI_FOC_VOLP 1
#define UI_FOC_CARD 2
#define UI_FOC_CHEV 3
#define UI_FOC_GEAR 4

// item85:报纸入口隐藏,firmware 侧 icon_rot 固定 5 项轮转。
static int icon_rot(int cur, int dir) { return (cur + dir + 5) % 5; }

static int news_int_min(const char *v) {
    if (!v || !*v) return 120;
    int n = atoi(v);
    if (n < 10) return 10;
    if (n > 1440) return 1440;
    return n;
}

// 页历史栈(与 demo_playback.c 同构)
#define PB_CARD_HIST 48
static int s_card_off, s_card_adv;
static bool s_card_more;
static bool s_bub_force;
static int  s_card_hist[PB_CARD_HIST];
static int  s_card_hist_n;
static void next_page(void) {
    if (!s_card_more || s_card_adv <= 0) return;
    if (s_card_hist_n < PB_CARD_HIST) s_card_hist[s_card_hist_n++] = s_card_off;
    s_card_off += s_card_adv;
    s_card_adv = 0; s_card_more = false; s_bub_force = true;
}
static void prev_page(void) {
    if (s_card_hist_n <= 0) return;
    s_card_off = s_card_hist[--s_card_hist_n];
    s_card_adv = 0; s_card_more = false; s_bub_force = true;
}
static void reset(void) { s_card_off = 0; s_card_adv = 0; s_card_more = false; s_bub_force = true; s_card_hist_n = 0; }

// v1.5.1 自动翻页门槛(与 demo_stream.c 同构):固定 4s/页;手动接管/按住中/非答话/无下页都禁自动。
#define CARD_PAGE_MS 4000
static bool auto_page_allowed(bool manual, int hold, int ui_state, bool more) {
    return !manual && !hold && ui_state == 5 && more;
}
static bool turn_end_clears(bool failed, bool answer_complete) {
    return failed || !answer_complete;
}

// item71 手动连翻节奏(与 demo_stream.c 同构):LONG 认定后 800ms 首翻,之后 1.5s/页。
#define PAGE_HOLD_FIRST_US    800000LL
#define PAGE_HOLD_INTERVAL_US 1500000LL
static long long page_hold_initial_due(long long long_evt_us) { return long_evt_us + PAGE_HOLD_FIRST_US; }
static long long page_hold_next_due(long long flip_us) { return flip_us + PAGE_HOLD_INTERVAL_US; }

int main(void) {
    // ── icon_rot 5 项轮转(item85 隐藏报纸后) ──
    int seq[5], cur = 0;
    for (int i = 0; i < 5; i++) { cur = icon_rot(cur, +1); seq[i] = cur; }
    assert(seq[0]==1 && seq[1]==2 && seq[2]==3 && seq[3]==4 && seq[4]==0);
    cur = 0;
    for (int i = 0; i < 5; i++) { cur = icon_rot(cur, -1); seq[i] = cur; }
    assert(seq[0]==4 && seq[1]==3 && seq[2]==2 && seq[3]==1 && seq[4]==0);

    // ── news_int_min ──
    assert(news_int_min(NULL) == 120);
    assert(news_int_min("") == 120);
    assert(news_int_min("0") == 10);
    assert(news_int_min("5") == 10);
    assert(news_int_min("10") == 10);
    assert(news_int_min("120") == 120);
    assert(news_int_min("1440") == 1440);
    assert(news_int_min("9999") == 1440);
    // 注意:firmware 侧 h_save 已拒非数字,prov_news_int_min 收到的必是数字串;
    // atoi("abc")=0→钳到10,此处只验数字路径
    assert(news_int_min("abc") == 10);

    // ── 页历史栈 ──
    reset();
    // 模拟 3 页文本,每页推进 10 字节
    s_card_off = 0; s_card_adv = 10; s_card_more = true;
    next_page(); assert(s_card_off == 10 && s_card_hist_n == 1 && s_card_hist[0] == 0);
    s_card_adv = 10; s_card_more = true;
    next_page(); assert(s_card_off == 20 && s_card_hist_n == 2 && s_card_hist[1] == 10);
    s_card_adv = 10; s_card_more = false;   // 末页
    next_page(); assert(s_card_off == 20 && s_card_hist_n == 2);  // 末页不再前进
    prev_page(); assert(s_card_off == 10 && s_card_hist_n == 1);
    prev_page(); assert(s_card_off == 0 && s_card_hist_n == 0);
    prev_page(); assert(s_card_off == 0 && s_card_hist_n == 0);   // 首页不动
    // DOWN 再前进:hist 应重新累积
    s_card_adv = 10; s_card_more = true;
    next_page(); assert(s_card_off == 10 && s_card_hist_n == 1);

    // ── v1.5.1 自动翻页门槛 ──
    assert(CARD_PAGE_MS == 4000);
    assert(auto_page_allowed(false, 0, 5, true));
    assert(!auto_page_allowed(true, 0, 5, true));    // 手动接管后本条禁自动
    assert(!auto_page_allowed(false, 2, 5, true));   // 按住连翻中自动让位
    assert(!auto_page_allowed(false, 0, 3, true));   // 用户原话不自动翻
    assert(!auto_page_allowed(false, 0, 5, false));  // 末页停住
    assert(!turn_end_clears(false, true));           // 完整成功答话留屏
    assert(turn_end_clears(true, true));             // 失败轮仍清后写红字
    assert(turn_end_clears(false, false));           // 半残/abort 未答完仍清

    // ── item71 手动连翻节奏 ──
    assert(PAGE_HOLD_FIRST_US == 800000LL);
    assert(PAGE_HOLD_INTERVAL_US == 1500000LL);
    assert(page_hold_initial_due(300000) == 1100000);   // 按下约 300ms 认定后,首翻理论约 1.1s
    assert(page_hold_next_due(1100000) == 2600000);     // 之后每页间隔 1.5s
    assert(PAGE_HOLD_FIRST_US < PAGE_HOLD_INTERVAL_US); // 首翻必须早于后续连翻间隔

    printf("v14 logic selftest: ALL PASS\n");
    return 0;
}
