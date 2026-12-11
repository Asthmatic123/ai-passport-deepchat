// main/news_rss.c —— v1.5 板载 RSS 新闻抓取(2026-12-02 维护者批)。
// 方案:播报定时器触发时先 HTTPS GET 中新网 RSS,流式/轻量解析 XML,
// 只留最新 3-5 条的标题+pubDate+摘要(常驻缓冲几百字节),TLS 峰值与 chat 同级。
// 时间筛选:只取过去 36h(SNTP 已同步)内的条目;无符合返回 0,调用方落回退。
// 去重:上次播报标题存 RAM(免 NVS 磨损,重启清零可接受,冷启动重复播一条可接受)。
//
// RSS 源选择:中新网即时新闻 https://www.chinanews.com.cn/rss/scroll-news.xml
//   理由:①国内直连稳定,无海外 CDN/反爬;②Content-Type text/xml,无 gzip;③
//   每 item ~287B(实测),30 条约 15KB,流式解析内存可控;④更新时间频繁(分钟级),
//   24-36h 窗口内必有新鲜条目;⑤来源权威,播报口播「据中新网」可信。
//   备选 china.xml/world.xml 各 30 条但更新慢(小时级),scroll-news.xml 最新最快。
#include "news_rss.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define NRSS_HOST "www.chinanews.com.cn"
#define NRSS_URL  "https://" NRSS_HOST "/rss/scroll-news.xml"
#define NRSS_TIMEOUT_MS 20000               // RSS 抓取超时:比 chat 短,失败快落回退
#define NRSS_READ_CAP   512                 // HTTP 读块(流式解析用,不留全量)

static const char *TAG = "newsrss";

// ── 去重状态(RAM,重启清零) ──
static char s_last_title[NEWS_TITLE_CAP];
static bool s_has_last;

bool news_rss_dup_check(const char *title) {
    if (!s_has_last || !title || !title[0]) return false;
    return strncmp(s_last_title, title, NEWS_TITLE_CAP) == 0;
}
void news_rss_dup_mark(const char *title) {
    if (!title || !title[0]) return;
    strncpy(s_last_title, title, NEWS_TITLE_CAP - 1);
    s_last_title[NEWS_TITLE_CAP - 1] = 0;
    s_has_last = true;
    ESP_LOGI(TAG, "dup mark: %.40s", s_last_title);
}

// ── RFC-822/2822 日期解析(只支持「Wed, 2 Dec 2026 01:37:57 +0800」格式,
// 中新网 RSS 实测即此式;解析失败返回 0,该条被时间筛掉) ──
static const char *MONTHS[] = {"Jan","Feb","Mar","Apr","May","Jun",
                               "Jul","Aug","Sep","Oct","Nov","Dec"};
static time_t rfc822_to_epoch(const char *s) {
    if (!s) return 0;
    // 跳过星期前缀 "Wed, "
    const char *p = strchr(s, ',');
    if (p) p++; else p = s;
    while (*p == ' ') p++;
    // day
    if (*p < '0' || *p > '9') return 0;
    int day = (int)strtol(p, (char **)&p, 10);
    while (*p == ' ') p++;
    // month
    int mon = 0;
    for (int i = 0; i < 12; i++) {
        if (strncmp(p, MONTHS[i], 3) == 0) { mon = i + 1; p += 3; break; }
    }
    if (!mon) return 0;
    while (*p == ' ') p++;
    // year
    int year = (int)strtol(p, (char **)&p, 10);
    while (*p == ' ') p++;
    // hour:min:sec
    int hh = (int)strtol(p, (char **)&p, 10);
    if (*p == ':') p++;
    int mm = (int)strtol(p, (char **)&p, 10);
    if (*p == ':') p++;
    int ss = (int)strtol(p, (char **)&p, 10);
    // timezone(+0800/-0500):解析但本固件 TZ=CST-8,直接按本地算
    // ponytail:忽略时区偏移,中新网固定 +0800 与 CST-8 一致;若换源需补偏移。
    struct tm t = {0};
    t.tm_year = year - 1900; t.tm_mon = mon - 1; t.tm_mday = day;
    t.tm_hour = hh; t.tm_min = mm; t.tm_sec = ss; t.tm_isdst = -1;
    return mktime(&t);
}

// ── 流式 XML 解析:4KB 滚动窗口,找 <item>…</item> 完整块,只留 3-5 条字段 ──
// 状态机不用:每块内找完整 <item>…</item>,缺字段/时间过期即弃,够 max 即停。

// 在流块里找子串(不跨块,块内匹配;跨块标签罕见,漏一条可接受)
static const char *find_tag(const char *buf, size_t len, const char *tag) {
    size_t tl = strlen(tag);
    if (len < tl) return NULL;
    for (size_t i = 0; i + tl <= len; i++)
        if (memcmp(buf + i, tag, tl) == 0) return buf + i;
    return NULL;
}

// 返回 s[0..len) 中第一个非法 UTF-8 序列的偏移;全合法返回 len。
// 2026-12-02 实测:中新网 RSS 个别条目带非法字节,直发 DeepSeek chat 被 400
// "invalid unicode code point" 打回——材料串必须先净化。
// ponytail:不查 overlong/代理区/surrogate,服务端只要求合法 UTF-8 编码;
// 升级点=换 mbedtls/mbedtls 的严格校验。
static size_t utf8_bad(const char *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i++; continue; }
        int need;
        if ((c & 0xE0) == 0xC0) need = 1;
        else if ((c & 0xF0) == 0xE0) need = 2;
        else if ((c & 0xF8) == 0xF0) need = 3;
        else return i;                          // 孤立续字节/非法头
        if (i + (size_t)need >= len) return i;  // 截断在字符中间
        for (int k = 1; k <= need; k++)
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) return i;
        i += (size_t)need + 1;
    }
    return len;
}

// 处理一个 <item>…</item> 完整块(已在 buf 里找到边界)
static void rss_parse_item(int *count, news_item_t *out, int max_out,
                           const char *item, size_t len) {
    // 提取三个字段:title / pubDate / description
    const char *tp = find_tag(item, len, "<title>");
    const char *pp = find_tag(item, len, "<pubDate>");
    const char *dp = find_tag(item, len, "<description>");
    if (!tp || !pp || !dp) return;               // 缺字段跳过
    tp += 7; pp += 9; dp += 12;
    const char *te = find_tag(tp, len - (size_t)(tp - item), "</title>");
    const char *pe = find_tag(pp, len - (size_t)(pp - item), "</pubDate>");
    const char *de = find_tag(dp, len - (size_t)(dp - item), "</description>");
    if (!te || !pe || !de) return;
    // 清洗:去首尾空白与全角空格(中新网 description 常带 　　缩进)
    while (tp < te && (*tp == ' ' || *tp == '\t' || *tp == '\n' || *tp == '\r' ||
                      ((*tp == (char)0xE3) && tp + 2 < te &&
                       (unsigned char)tp[1] == 0x80 && (unsigned char)tp[2] == 0x80))) {
        if (*tp == (char)0xE3) tp += 3; else tp++;
    }
    while (te > tp && (te[-1] == ' ' || te[-1] == '\t' || te[-1] == '\n' || te[-1] == '\r')) te--;
    size_t tlen = (size_t)(te - tp);
    if (tlen == 0 || tlen >= NEWS_TITLE_CAP) return;
    {   // 非法 UTF-8 截到坏点之前(2026-12-02 chat 400 案)
        size_t bad = utf8_bad(tp, tlen);
        if (bad < tlen) { tlen = bad; if (tlen == 0) return; }
    }
    // description 摘要截断:取前 NEWS_SUMMARY_CAP-1 字节,UTF-8 续字节不劈
    size_t dlen = (size_t)(de - dp);
    while (dp < de && (*dp == ' ' || *dp == '\t' || *dp == '\n' || *dp == '\r' ||
                      ((*dp == (char)0xE3) && dp + 2 < de &&
                       (unsigned char)dp[1] == 0x80 && (unsigned char)dp[2] == 0x80))) {
        if (*dp == (char)0xE3) dp += 3; else dp++;
    }
    while (de > dp && (de[-1] == ' ' || de[-1] == '\t' || de[-1] == '\n' || de[-1] == '\r')) de--;
    dlen = (size_t)(de - dp);
    if (dlen >= NEWS_SUMMARY_CAP) {
        dlen = NEWS_SUMMARY_CAP - 1;
        while (dlen > 0 && ((unsigned char)dp[dlen] & 0xC0) == 0x80) dlen--;
    }
    {   // 非法 UTF-8 截到坏点之前
        size_t bad = utf8_bad(dp, dlen);
        if (bad < dlen) dlen = bad;
    }
    if (dlen == 0) return;
    // pubDate 截断到 47B(pubbuf 48B 含 NUL)
    size_t plen = (size_t)(pe - pp);
    if (plen > 47) plen = 47;
    // 时间筛选:只收过去 36h 内
    char pubbuf[48];
    memcpy(pubbuf, pp, plen); pubbuf[plen] = 0;
    time_t ep = rfc822_to_epoch(pubbuf);
    time_t now = time(NULL);
    if (ep <= 0 || now <= 0 || (now - ep) > NEWS_FRESH_SEC || (now - ep) < -3600) {
        ESP_LOGI(TAG, "skip stale/bad date: %s (ep=%ld now=%ld)", pubbuf, (long)ep, (long)now);
        return;
    }
    if (*count >= max_out) return;               // 满了不再收
    news_item_t *it = &out[*count];
    memcpy(it->title, tp, tlen); it->title[tlen] = 0;
    memcpy(it->summary, dp, dlen); it->summary[dlen] = 0;
    it->pub_epoch = ep;
    it->pub_us = esp_timer_get_time();
    (*count)++;
    ESP_LOGI(TAG, "item[%d] %.40s | %s", *count - 1, it->title, pubbuf);
}

// 流式喂块:维护一个 4KB 滚动窗口,找 <item>…</item> 完整块交给 rss_parse_item
#define NRSS_WIN 4096
typedef struct {
    char     win[NRSS_WIN];
    size_t   wlen;
    news_item_t *out;
    int      count;
    int      max_out;
} rss_stream_t;

static void rss_stream_init(rss_stream_t *s, news_item_t *items, int max) {
    memset(s, 0, sizeof(*s));
    s->out = items; s->max_out = max;
}

static void rss_stream_feed(rss_stream_t *s, const char *buf, size_t len) {
    // 追加到滚动窗口
    if (s->wlen + len > NRSS_WIN) {
        size_t drop = s->wlen + len - NRSS_WIN;
        if (drop >= s->wlen) { s->wlen = 0; }
        else { memmove(s->win, s->win + drop, s->wlen - drop); s->wlen -= drop; }
    }
    memcpy(s->win + s->wlen, buf, len);
    s->wlen += len;
    // 找所有完整 <item>…</item> 块
    size_t pos = 0;
    while (pos + 13 <= s->wlen) {                // "<item>"+"</item>" 最短 13B
        const char *ip = find_tag(s->win + pos, s->wlen - pos, "<item>");
        if (!ip) break;
        size_t is = (size_t)(ip - s->win);
        const char *ie = find_tag(ip + 6, s->wlen - is - 6, "</item>");
        if (!ie) break;                          // item 未完整,等下块
        size_t ielen = (size_t)(ie - ip) + 7;    // 含 </item>
        rss_parse_item(&s->count, s->out, s->max_out, ip, ielen);
        pos = is + ielen;
        if (s->count >= s->max_out) return;
    }
    // 保留未消费的尾部(可能含不完整 <item>)
    if (pos > 0) {
        size_t keep = s->wlen - pos;
        memmove(s->win, s->win + pos, keep);
        s->wlen = keep;
    }
}

// ponytail:win 静态而非栈上——调用方在 stream_task(8KB 栈),4KB 栈帧会爆栈保护。
// 单调用者(ds_news_try_rss 仅 stream_task 新闻调度调用),无并发,静态安全。
// 升级点=若未来多任务并发抓 RSS,改为按任务 malloc/free。
static rss_stream_t s_stream;

int news_rss_fetch(news_item_t *items, int max_items) {
    if (!items || max_items <= 0) return 0;
    esp_http_client_config_t cfg = {
        .url = NRSS_URL,
        .method = HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .timeout_ms = NRSS_TIMEOUT_MS,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) { ESP_LOGW(TAG, "http init fail"); return 0; }
    esp_err_t oe = esp_http_client_open(h, 0);
    if (oe != ESP_OK) {
        ESP_LOGW(TAG, "http open fail %s", esp_err_to_name(oe));
        esp_http_client_cleanup(h);
        return 0;
    }
    if (esp_http_client_fetch_headers(h) < 0) {
        ESP_LOGW(TAG, "fetch headers fail");
        esp_http_client_close(h); esp_http_client_cleanup(h);
        return 0;
    }
    int code = esp_http_client_get_status_code(h);
    if (code != 200) {
        ESP_LOGW(TAG, "HTTP %d", code);
        esp_http_client_close(h); esp_http_client_cleanup(h);
        return 0;
    }
    rss_stream_init(&s_stream, items, max_items);
    char rb[NRSS_READ_CAP];
    int total = 0;
    for (;;) {
        int n = esp_http_client_read(h, rb, sizeof(rb));
        if (n <= 0) break;
        total += n;
        rss_stream_feed(&s_stream, rb, (size_t)n);
        if (s_stream.count >= max_items) break;   // 够了就停读(省流量省时间)
        if (total > 65536) break;                 // 安全上限:防异常大响应
    }
    ESP_LOGI(TAG, "rss fetch done bytes=%d items=%d", total, s_stream.count);
    esp_http_client_close(h);                    // 读尽或主动停:close 关连接
    esp_http_client_cleanup(h);
    return s_stream.count;
}
