// main/mem.c —— v1.7 对话记忆(NVS prov/"mem")。纯逻辑,prov_get/prov_set_str 由 provision.c 提供,
// host test 用 RAM 桩替身,故本文件不含任何 ESP 头。
#include "mem.h"
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

int prov_get(const char *key, char *buf, size_t cap);      // provision.c / host 桩
void prov_set_str(const char *key, const char *val);       // provision.c / host 桩

#define MEM_KEY        "mem"
#define MEM_MAX_ITEMS  20
#define MEM_MAX_TOTAL  1536
#define MEM_LINE_CAP   60     // <mem> 检出内容的 UTF-8 字节上限
#define MEM_MAX_LINES  64     // mem_replace 输入行数护栏(防病态 blob 撑爆栈数组)
#define MEM_CONTENT_CAP 256   // <mem> 段内容拷贝上限(再经 line_clean 截 60B)

static int blob_load(char *buf, size_t cap) {
    if (!buf || cap < 2) return 0;
    int n = prov_get(MEM_KEY, buf, cap);
    if (n <= 0) { buf[0] = 0; return 0; }
    buf[cap - 1] = 0;
    return (int)strlen(buf);
}

// 单条归一化:去首尾空白、剔除 '<' '>'、UTF-8 边界截到 maxb 字节。写 dst(cap),返回长度。
static int line_clean(const char *s, size_t sl, char *dst, size_t cap, size_t maxb) {
    while (sl && (s[0] == ' ' || s[0] == '\t' || s[0] == '\r' || s[0] == '\n')) { s++; sl--; }
    while (sl && (s[sl - 1] == ' ' || s[sl - 1] == '\t' || s[sl - 1] == '\r' || s[sl - 1] == '\n')) sl--;
    size_t lim = maxb < cap - 1 ? maxb : cap - 1;
    if (sl > lim) {                                 // UTF-8 边界截断:回退到字符首字节
        sl = lim;
        while (sl && ((unsigned char)s[sl] & 0xC0) == 0x80) sl--;
    }
    size_t o = 0;
    for (size_t i = 0; i < sl && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '<' || c == '>') continue;         // 去尖括号,防标记注入
        dst[o++] = (char)c;
    }
    dst[o] = 0;
    return (int)o;
}

// blob → 归一化存储:按行拆、清洗、去重、20 条/1536B 丢最旧。blob 可为 NULL/空(=清空)。
void mem_replace(const char *blob) {
    static char in[MEM_MAX_TOTAL + 2048];           // 输入上限 3584B:配网页解码 2047 + 余量
    size_t il = blob ? strlen(blob) : 0;
    if (il > sizeof(in) - 1) il = sizeof(in) - 1;
    if (blob && il) memcpy(in, blob, il);
    in[il] = 0;

    char *items[MEM_MAX_LINES];
    int   ilen[MEM_MAX_LINES];
    int   n = 0;
    char *p = in;
    while (*p && n < MEM_MAX_LINES) {
        char *nl = strchr(p, '\n');
        size_t sl = nl ? (size_t)(nl - p) : strlen(p);
        char clean[MEM_LINE_CAP * 8 + 8];               // 配网页手改行上限 480B,远宽于 LLM 60B
        int cl = line_clean(p, sl, clean, sizeof(clean), MEM_LINE_CAP * 8);
        if (cl > 0) {
            bool dup = false;
            for (int i = 0; i < n; i++)
                if ((int)strlen(items[i]) == cl && !memcmp(items[i], clean, (size_t)cl)) { dup = true; break; }
            if (!dup) {
                items[n] = (char *)malloc((size_t)cl + 1);   // strdup 的显式版,失败跳过
                if (items[n]) { memcpy(items[n], clean, (size_t)cl + 1); ilen[n] = cl; n++; }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    // 上限:条数/总长超限从头丢(最旧在前)
    int total = 0;
    for (int i = 0; i < n; i++) total += ilen[i] + 1;
    while (n > MEM_MAX_ITEMS || (n > 0 && total - 1 > MEM_MAX_TOTAL)) {
        total -= ilen[0] + 1;
        free(items[0]);
        memmove(items, items + 1, (size_t)(n - 1) * sizeof(items[0]));
        memmove(ilen, ilen + 1, (size_t)(n - 1) * sizeof(ilen[0]));
        n--;
    }
    static char out[MEM_MAX_TOTAL + 1];   // 与 in 同理:免 httpd 8K 栈再压 1.5K
    int o = 0;
    for (int i = 0; i < n && o < MEM_MAX_TOTAL; i++) {
        if (i) out[o++] = '\n';
        int cl = ilen[i];
        if (o + cl > MEM_MAX_TOTAL) cl = MEM_MAX_TOTAL - o;   // 兜底(上面已保证放得下)
        memcpy(out + o, items[i], (size_t)cl);
        o += cl;
        free(items[i]);
    }
    out[o] = 0;
    prov_set_str(MEM_KEY, out);
}

void mem_clear(void) { mem_replace(NULL); }

// 追加一条(<mem> 检出路径用):清洗到 60B 后整体走 mem_replace 归一化(去重/上限一致)。
int mem_add(const char *entry) {
    if (!entry || !*entry) return -1;
    char e[MEM_LINE_CAP + 8];
    int el = line_clean(entry, strlen(entry), e, sizeof(e), MEM_LINE_CAP);
    if (el <= 0) return -1;
    char blob[MEM_MAX_TOTAL + MEM_LINE_CAP + 2];
    int n = blob_load(blob, sizeof(blob));
    int o = n;
    if (o > 0) blob[o++] = '\n';
    memcpy(blob + o, e, (size_t)el + 1);
    mem_replace(blob);
    return 0;
}

int mem_load(char *buf, size_t cap) { return blob_load(buf, cap); }

// 注入段:"\n[我记得的]\n- 条目…";空记忆返回 0。逐行输出,末行超长按 UTF-8 边界截。
int mem_prompt(char *buf, size_t cap) {
    if (!buf || cap < 16) return 0;
    char blob[MEM_MAX_TOTAL + 1];
    if (blob_load(blob, sizeof(blob)) <= 0 || !blob[0]) return 0;
    int o = snprintf(buf, cap, "\n[我记得的]");
    if (o < 0 || (size_t)o >= cap) return 0;
    char *p = blob;
    while (*p) {
        char *nl = strchr(p, '\n');
        size_t ll = nl ? (size_t)(nl - p) : strlen(p);
        if (ll) {
            size_t room = cap - (size_t)o - 1;
            size_t take = ll + 3 < room ? ll : (room > 3 ? room - 3 : 0);
            // UTF-8 边界:take 落在续字节上说明该汉字被劈,回退到其首字节
            while (take > 0 && take < ll && ((unsigned char)p[take] & 0xC0) == 0x80) take--;
            if (take) {
                int w = snprintf(buf + o, cap - (size_t)o, "\n- %.*s", (int)take, p);
                if (w > 0) o += w;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    buf[o < (int)cap ? o : (int)cap - 1] = 0;
    return o;
}

// v1.7.1:LLM 不吐 <mem> 的兜底——扫用户原话关键词,取其后内容直存。
// 关键词按长度降序匹配;命中后剥掉开头标点/空白再 mem_add。
void mem_capture_user(const char *user_text) {
    if (!user_text || !*user_text) return;
    static const char *KW[] = { "记一下", "备忘", "别忘", "记住" };
    const char *hit = NULL;
    for (int i = 0; i < 4 && !hit; i++) {
        const char *p = strstr(user_text, KW[i]);
        if (p) hit = p + strlen(KW[i]);
    }
    if (!hit) return;
    // 剥开头标点/空白:ASCII 逐字节,全角按 UTF-8 串前缀剥
    static const char *PUNCT[] = { "：", "，", "。", "！", "、", "；", " " };
    for (;;) {
        if (*hit == ' ' || *hit == '\t' || *hit == ':' || *hit == ',' ||
            *hit == '.' || *hit == '!' || *hit == '?') { hit++; continue; }
        int adv = 0;
        for (int i = 0; i < 7; i++) {
            size_t l = strlen(PUNCT[i]);
            if (!strncmp(hit, PUNCT[i], l)) { adv = (int)l; break; }
        }
        if (!adv) break;
        hit += adv;
    }
    mem_add(hit);                    // mem_add 内部 trim/清洗/60B/去重/上限
}

// 匹配 mem 标签:容忍大小写、括号内空白、全角＜＞(U+FF1C/FF0F/FF1E)、
// 以及模型把尖括号写成 ? 的形态(?mem?…?/mem?,2026-12-07 串口 hex 实证 siliconflow 输出)。
// 返回标签字节数,不匹配=0。
static size_t tag_len(const char *b, size_t len, size_t pos, bool closing) {
    size_t i = pos;
    if (i < len && (b[i] == '<' || b[i] == '?')) i++;
    else if (i + 3 <= len && !memcmp(b + i, "\xEF\xBC\x9C", 3)) i += 3;   // ＜
    else return 0;
    if (closing) {
        while (i < len && (b[i] == ' ' || b[i] == '\t')) i++;   // ? /mem? 容忍
        if (i < len && b[i] == '/') i++;
        else if (i + 3 <= len && !memcmp(b + i, "\xEF\xBC\x8F", 3)) i += 3; // ／
        else return 0;
    }
    while (i < len && (b[i] == ' ' || b[i] == '\t')) i++;
    if (i + 3 > len) return 0;
    if (tolower((unsigned char)b[i]) != 'm' ||
        tolower((unsigned char)b[i + 1]) != 'e' ||
        tolower((unsigned char)b[i + 2]) != 'm') return 0;
    i += 3;
    while (i < len && (b[i] == ' ' || b[i] == '\t')) i++;
    if (i < len && (b[i] == '>' || b[i] == '?')) i++;
    else if (i + 3 <= len && !memcmp(b + i, "\xEF\xBC\x9E", 3)) i += 3;   // ＞
    else return 0;
    return i - pos;
}

// 剔除 <mem>…</mem>:完整段取内容 mem_add 后从 buf 删除;出现开标签无闭合则从该处截断。
// 就地改写,返回新长度(buf 需可写,len 为有效字节数)。
size_t mem_extract(char *buf, size_t len) {
    if (!buf || !len) return len;
    size_t w = 0, r = 0;
    while (r < len) {
        size_t tl = tag_len(buf, len, r, false);
        if (tl) {
            const char *close = NULL;
            size_t cl = 0;
            for (size_t i = r + tl; i < len; i++) {
                size_t t = tag_len(buf, len, i, true);
                if (t) { close = buf + i; cl = t; break; }
            }
            if (!close) { len = r; break; }          // 半截标记:剩余全丢,防上屏/播报
            char tmp[MEM_CONTENT_CAP];
            size_t cnt = (size_t)(close - (buf + r + tl));
            if (cnt >= sizeof(tmp)) cnt = sizeof(tmp) - 1;
            memcpy(tmp, buf + r + tl, cnt);
            tmp[cnt] = 0;
            mem_add(tmp);                            // 内部 trim/去<>/60B/去重/上限
            r = (size_t)(close - buf) + cl;
            continue;
        }
        buf[w++] = buf[r++];
    }
    buf[w] = 0;
    return w;
}
