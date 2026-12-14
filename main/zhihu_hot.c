// main/zhihu_hot.c —— item98 知乎热榜(试做):流式抓 RSS,剥标签解实体,前 5 条标题+摘要。
// 源:https://hub.slarker.me/zhihu/hot (RSS ~43KB,30 条)。够数即停读,不缓存整包。
#include "zhihu_hot.h"
#include "demo.h"                  // prov_get / prov_set_str
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define ZH_URL        "https://hub.slarker.me/zhihu/hot"
#define ZH_TIMEOUT_MS 20000
#define ZH_READ_CAP   512
#define ZH_WIN        6144         // 滚动窗口:够装 1-2 个 item(带 HTML 描述)
#define ZH_NVS_KEY    "ztitles"

static const char *TAG = "zhihu";

// ── HTML 清洗:剥标签、解常见实体、压空白、UTF-8 截断 ──
static size_t utf8_safe_cut(const char *s, size_t n) {
    size_t i = n;
    while (i > 0 && ((unsigned char)s[i - 1] & 0xC0) == 0x80) i--;   // 回退到引导字节之后
    if (i == 0) return 0;
    unsigned char b = (unsigned char)s[i - 1];
    int need = (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 1;
    if ((size_t)need > n - (i - 1)) return i - 1;                    // 序列不完整,砍首字节
    return n;
}

// 两遍:先实体解码(&lt;p&gt; 这类双层转义会变回真标签),再剥 <...> 并压空白。
static void strip_html(const char *src, size_t slen, char *out, size_t cap) {
    size_t o = 0;
    const char *p = src, *e = src + slen;
    while (p < e && o + 4 < cap) {               // pass1:实体解码,标签原样保留
        if (*p == '&') {
            const char *q = p + 1, *semi = q;
            while (semi < e && *semi != ';' && (size_t)(semi - q) < 8) semi++;
            if (semi < e && *semi == ';') {
                size_t L = (size_t)(semi - q);
                char one = 0;
                if (L == 3 && !strncmp(q, "amp", 3)) one = '&';
                else if (L == 2 && !strncmp(q, "lt", 2)) one = '<';
                else if (L == 2 && !strncmp(q, "gt", 2)) one = '>';
                else if (L == 4 && !strncmp(q, "quot", 4)) one = '"';
                else if (L == 4 && !strncmp(q, "apos", 4)) one = '\'';
                else if (L == 4 && !strncmp(q, "nbsp", 4)) one = ' ';
                else if (L == 3 && !strncmp(q, "#39", 3)) one = '\'';
                else if (L >= 2 && q[0] == '#') {
                    int v = 0; int ok = 1;
                    for (size_t k = 1; k < L; k++) {
                        if (q[k] < '0' || q[k] > '9') { ok = 0; break; }
                        v = v * 10 + (q[k] - '0');
                    }
                    if (ok && v >= 32 && v < 127) one = (char)v;
                }
                if (one) { out[o++] = one; p = semi + 1; continue; }
            }
            p++;                                 // 未知实体丢弃
            continue;
        }
        out[o++] = *p++;
    }
    out[o] = 0;
    size_t w = 0;                                // pass2:剥标签+压空白(就地收缩)
    int sp = 0, intag = 0;
    for (size_t i = 0; i < o; i++) {
        char c = out[i];
        if (intag) { if (c == '>') intag = 0; continue; }
        if (c == '<') { intag = 1; continue; }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!sp && w > 0) { out[w++] = ' '; sp = 1; }
            continue;
        }
        out[w++] = c; sp = 0;
    }
    while (w > 0 && out[w - 1] == ' ') w--;
    w = utf8_safe_cut(out, w);
    out[w] = 0;
}

// ── 流式解析:窗口内找 <item>…</item>,取 title/description ──
typedef struct {
    char win[ZH_WIN + 1];
    size_t wlen;
    zhihu_item_t *out;
    int count, max_out;
} zh_stream_t;

static char *find_sub(char *s, size_t n, const char *pat) {
    size_t pl = strlen(pat);
    if (n < pl) return NULL;
    for (size_t i = 0; i + pl <= n; i++)
        if (!strncmp(s + i, pat, pl)) return s + i;
    return NULL;
}

static void cdata_trim(char **p, char **e) {
    if ((size_t)(*e - *p) >= 9 && !strncmp(*p, "<![CDATA[", 9)) *p += 9;
    if ((size_t)(*e - *p) >= 3 && !strncmp(*e - 3, "]]>", 3)) *e -= 3;
}

static void zh_parse_item(zh_stream_t *s, char *blk, size_t len) {
    if (s->count >= s->max_out) return;
    char *ts = find_sub(blk, len, "<title>");
    char *te = ts ? find_sub(ts, len - (size_t)(ts - blk), "</title>") : NULL;
    if (!ts || !te) return;
    char *p = ts + 7, *q = te;
    cdata_trim(&p, &q);
    zhihu_item_t *it = &s->out[s->count];
    strip_html(p, (size_t)(q - p), it->title, sizeof(it->title));
    if (!it->title[0]) return;

    char *ds = find_sub(blk, len, "<description>");
    char *de = ds ? find_sub(ds, len - (size_t)(ds - blk), "</description>") : NULL;
    it->summary[0] = 0;
    if (ds && de) {
        char *dp = ds + 13, *dq = de;
        cdata_trim(&dp, &dq);
        strip_html(dp, (size_t)(dq - dp), it->summary, sizeof(it->summary));
    }
    s->count++;
    ESP_LOGI(TAG, "item[%d] %.60s", s->count - 1, it->title);
}

static void zh_feed(zh_stream_t *s, const char *buf, size_t len) {
    if (s->wlen + len > ZH_WIN) {                 // 窗口满:丢最旧(保持尾部完整)
        size_t drop = s->wlen + len - ZH_WIN;
        if (drop >= s->wlen) s->wlen = 0;
        else { memmove(s->win, s->win + drop, s->wlen - drop); s->wlen -= drop; }
    }
    memcpy(s->win + s->wlen, buf, len);
    s->wlen += len;
    s->win[s->wlen] = 0;
    size_t pos = 0;
    for (;;) {
        char *ip = find_sub(s->win + pos, s->wlen - pos, "<item>");
        if (!ip) break;
        size_t is = (size_t)(ip - s->win);
        char *ie = find_sub(ip + 6, s->wlen - is - 6, "</item>");
        if (!ie) break;
        size_t ielen = (size_t)(ie - ip) + 7;
        zh_parse_item(s, ip, ielen);
        pos = is + ielen;
        if (s->count >= s->max_out) break;
    }
    if (pos > 0) { memmove(s->win, s->win + pos, s->wlen - pos); s->wlen -= pos; s->win[s->wlen] = 0; }
}

int zhihu_fetch(zhihu_item_t *items, int max_items) {
    if (!items || max_items <= 0) return 0;
    // 6KB 滚动窗口只活在抓取几秒里;常驻 .bss 会把无 PSRAM 的 TLS 堆余量白白磨掉。
    zh_stream_t *st = calloc(1, sizeof(*st));
    if (!st) { ESP_LOGW(TAG, "stream alloc fail"); return 0; }
    st->out = items; st->max_out = max_items;
    memset(items, 0, sizeof(zhihu_item_t) * (size_t)max_items);
    esp_http_client_config_t cfg = {
        .url = ZH_URL,
        .method = HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .timeout_ms = ZH_TIMEOUT_MS,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) { ESP_LOGW(TAG, "http init fail"); free(st); return 0; }
    if (esp_http_client_open(h, 0) != ESP_OK) {
        ESP_LOGW(TAG, "http open fail"); esp_http_client_cleanup(h); free(st); return 0;
    }
    if (esp_http_client_fetch_headers(h) < 0) {
        ESP_LOGW(TAG, "fetch headers fail"); esp_http_client_close(h); esp_http_client_cleanup(h); free(st); return 0;
    }
    if (esp_http_client_get_status_code(h) != 200) {
        ESP_LOGW(TAG, "HTTP %d", esp_http_client_get_status_code(h));
        esp_http_client_close(h); esp_http_client_cleanup(h); free(st); return 0;
    }
    char rb[ZH_READ_CAP];
    int total = 0;
    for (;;) {
        int n = esp_http_client_read(h, rb, sizeof(rb));
        if (n <= 0) break;
        total += n;
        zh_feed(st, rb, (size_t)n);
        if (st->count >= max_items) break;
        if (total > 65536) break;
    }
    int count = st->count;
    ESP_LOGI(TAG, "fetch done bytes=%d items=%d", total, count);
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    free(st);
    return count;
}

// ── 去重:NVS ztitles,最近 5 条标题,换行分隔 ──
#define ZH_NVS_CAP (ZH_MAX_ITEMS * (ZH_TITLE_CAP + 1) + 2)

bool zhihu_seen(const char *title) {
    if (!title || !title[0]) return true;
    char buf[ZH_NVS_CAP];
    if (prov_get(ZH_NVS_KEY, buf, sizeof(buf)) <= 0) return false;
    size_t tl = strlen(title);
    const char *p = buf;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == tl && !strncmp(p, title, l)) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

void zhihu_mark(const char *title) {
    if (!title || !title[0]) return;
    char old[ZH_NVS_CAP], buf[ZH_NVS_CAP];
    int n = prov_get(ZH_NVS_KEY, old, sizeof(old));
    size_t tl = strlen(title);
    if (tl > ZH_TITLE_CAP - 1) tl = ZH_TITLE_CAP - 1;
    size_t o = 0;
    memcpy(buf, title, tl); o = tl; buf[o++] = '\n';
    int kept = 0;
    if (n > 0) {
        const char *p = old;
        while (*p && kept < ZH_MAX_ITEMS - 1) {
            const char *e = strchr(p, '\n');
            size_t l = e ? (size_t)(e - p) : strlen(p);
            if (l && o + l + 1 < sizeof(buf)) {
                memcpy(buf + o, p, l); o += l; buf[o++] = '\n';
                kept++;
            }
            if (!e) break;
            p = e + 1;
        }
    }
    buf[o] = 0;
    prov_set_str(ZH_NVS_KEY, buf);
    ESP_LOGI(TAG, "mark %.40s (kept %d)", title, kept);
}
