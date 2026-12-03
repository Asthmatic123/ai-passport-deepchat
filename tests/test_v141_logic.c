// tests/test_v141_logic.c —— v1.4.1 纯逻辑 host 自测(与 main/provision.c 同构拷贝,改动须同步):
//   1) voice_opts:Qwen 精选 6 项输出无 optgroup,DS 3 项,表外现值兜底
//   2) 瘦身截断账:P_VAL 512 解码上限、scan JSON P_JSON 1024 截断安全、textarea 转义 P_BODY-16 护栏
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#define P_BODY 2048
#define P_VAL  512
#define P_JSON 1024

static const char DS_VOICE_SPEC[] = "|默认(stella);stella|海星·女声;tide|暗潮·男声";
static const char QW_VOICE_SPEC[] =
    "|默认(longanqian);"
    "qiaoxiaojiao_v3.1|乔小娇;yunhuanhuan_v3.1|云欢欢;wenhuaiqing_v3.1|温怀清;"
    "yeqinghe_v3.1|叶清禾;anruorou_v3.1|安若柔";

// ── voice_opts 拷贝(同步自 provision.c) ──
static int voice_opts(char *out, size_t cap, const char *spec, const char *cur) {
    size_t o = 0;
#define VLEFT() (o < cap ? cap - o : 0)
    if (cur[0]) {
        bool in = false;
        for (const char *p = spec; *p && !in; ) {
            const char *e = strchr(p, ';'); if (!e) e = p + strlen(p);
            const char *b = strchr(p, '|');
            if (b && (size_t)(b - p) == strlen(cur) && !strncmp(p, cur, b - p)) in = true;
            p = (*e == ';') ? e + 1 : e;
        }
        if (!in && VLEFT() > 8)
            o += snprintf(out + o, VLEFT(), "<option value=\"%s\" selected>%s(当前)</option>", cur, cur);
    }
    for (const char *p = spec; *p && VLEFT() > 16; ) {
        const char *e = strchr(p, ';'); if (!e) e = p + strlen(p);
        const char *b = strchr(p, '|');
        if (!b || b > e) break;
        size_t vl = (size_t)(b - p);
        bool sel = cur[0] ? (vl == strlen(cur) && !strncmp(p, cur, vl)) : (vl == 0);
        int w = snprintf(out + o, VLEFT(), "<option value=\"%.*s\"%s>", (int)vl, p, sel ? " selected" : "");
        if (w < 0 || (size_t)w >= VLEFT()) break;
        o += (size_t)w;
        for (const char *q = b + 1; q < e && VLEFT() > 12; q++) out[o++] = *q;
        w = snprintf(out + o, VLEFT(), "</option>");
        if (w < 0 || (size_t)w >= VLEFT()) break;
        o += (size_t)w;
        p = (*e == ';') ? e + 1 : e;
    }
    return (int)o;
#undef VLEFT
}

static int count_opts(const char *s) {
    int n = 0;
    for (const char *p = s; (p = strstr(p, "<option")); p++) n++;
    return n;
}

int main(void) {
    char buf[1024];

    // ① Qwen 精选:默认+5 女声共 6 项,无 optgroup,默认项空 cur 时 selected
    int n = voice_opts(buf, sizeof(buf), QW_VOICE_SPEC, "");
    assert(n > 0 && n < 1024);
    assert(count_opts(buf) == 6);
    assert(!strstr(buf, "optgroup"));
    assert(strstr(buf, "乔小娇") && strstr(buf, "叶清禾") && strstr(buf, "安若柔"));
    assert(!strstr(buf, "许南川") && !strstr(buf, "李白") && !strstr(buf, "龙楠"));
    assert(strstr(buf, "value=\"\" selected"));
    printf("qwen 6-item ok (%dB): %.80s...\n", n, buf);

    // ② NVS 选叶清禾:回显 selected 在正确项
    voice_opts(buf, sizeof(buf), QW_VOICE_SPEC, "yeqinghe_v3.1");
    assert(count_opts(buf) == 6);
    assert(strstr(buf, "value=\"yeqinghe_v3.1\" selected"));
    printf("qvoice selected ok\n");

    // ③ 表外旧值(如已删的龙楠):兜底首行 + 6 项,无静默改音
    voice_opts(buf, sizeof(buf), QW_VOICE_SPEC, "longnan_v3.1");
    assert(count_opts(buf) == 7);   // 兜底 1 + 表内 6
    assert(strstr(buf, "longnan_v3.1(当前)"));
    printf("stale-voice fallback ok\n");

    // ④ DS 表不动:3 项
    voice_opts(buf, sizeof(buf), DS_VOICE_SPEC, "");
    assert(count_opts(buf) == 3);
    printf("ds 3-item ok\n");

    // ⑤ scan JSON 截断账:24 条最坏 SSID(32B+转义)下 P_JSON 1024 内截断后仍是合法收尾?
    //    同构 provision.c h_scan 循环:护栏 off < P_JSON-64 / -32 保证截断点总在条目边界附近,尾串 "]}" 必写入。
    {
        char out[P_JSON];
        int off = snprintf(out, P_JSON, "{\"scanned\":true,\"aps\":[");
        int written = 0;
        for (int i = 0; i < 24 && off < P_JSON - 64; i++) {
            if (i) out[off++] = ',';
            off += snprintf(out + off, P_JSON - off, "{\"s\":\"");
            for (int j = 0; j < 32 && off < P_JSON - 32; j++) out[off++] = 'X';
            off += snprintf(out + off, P_JSON - off, "\",\"r\":%d}", -50);
            written = i + 1;
        }
        off += snprintf(out + off, P_JSON - off, "]}");
        assert(off < P_JSON);
        assert(written >= 17);   // 1024B 池至少装 17 个最坏 SSID 的 AP(实际 18 左右)
        printf("scan json cap ok: %d APs in %dB of %d\n", written, off, P_JSON);
    }

    // ⑥ textarea 转义账:最坏 511 个 '&' → 输出被 P_BODY-16 护栏截断,不越界
    {
        char body[P_BODY];
        char src[P_VAL]; memset(src, '&', P_VAL - 1); src[P_VAL - 1] = 0;
        int o = snprintf(body, P_BODY, "<textarea name=persona rows=10 spellcheck=false>");
        for (const char *p = src; *p && o < P_BODY - 16; p++)
            o += snprintf(body + o, P_BODY - o, "&amp;");
        o += snprintf(body + o, P_BODY - o, "</textarea>");
        assert(o < P_BODY);   // 永不越界,截断即钳制
        printf("textarea escape bounded ok: %dB of %d\n", o, P_BODY);
    }

    // ⑥ 替换算法回归:「最早 mark」循环与 subs 声明顺序无关——故意打乱 subs 顺序也必须全替换
    //    (旧「按序 strstr」在 @NEWS@ 排第二时跳过中段 mark,本次事故根因)
    {
        const char *PAGE = "A@LINKMODE@B@TTS@C@DVOICEOPTS@D@QVOICEOPTS@E@PERSONA_ON@F@PERSONA@G@NEWS@H@NEWS_INT@I@NEWSPROMPT@J";
        const char *marks[] = { "@NEWSPROMPT@","@NEWS@","@QVOICEOPTS@","@PERSONA@","@DVOICEOPTS@","@TTS@","@LINKMODE@","@NEWS_INT@","@PERSONA_ON@" }; // 故意乱序
        const char *tpl = PAGE; int left = 9;
        while (left > 0) {
            const char *best = NULL; int bi = -1;
            for (int i = 0; i < 9; i++) {
                const char *m = strstr(tpl, marks[i]);
                if (m && (!best || m < best)) { best = m; bi = i; }
            }
            assert(best);   // 还有 mark 没替换完
            tpl = best + strlen(marks[bi]);
            left--;
        }
        assert(!strchr(tpl, '@'));
        printf("earliest-mark substitution order-independent ok\n");
    }

    printf("ALL v1.4.1 logic checks PASS\n");
    return 0;
}
