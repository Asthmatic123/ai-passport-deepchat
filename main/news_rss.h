// main/news_rss.h —— v1.5 板载 RSS 新闻抓取(中新网即时新闻)对外接口。
// 设计:deepseek.c 定时新闻轮先调 news_rss_fetch,成功则注入结构化材料免模型自搜;
// 失败/无新鲜/全重复由调用方落回 v1.4 自搜路径。去重标题存 RAM(重启清零)。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define NEWS_MAX_ITEMS   5                  // 最多取 5 条候选(去重后取 Top1)
#define NEWS_TITLE_CAP   96                 // 单条标题上限(UTF-8 字节)
#define NEWS_SUMMARY_CAP 384                // 单条摘要上限(UTF-8 字节)
#define NEWS_SOURCE_NAME "中新网"           // 来源名(材料里点名用)
#define NEWS_FRESH_SEC   (36 * 3600)        // 新鲜度窗口:过去 36 小时(任务书 24-36h 取上限)

typedef struct {
    char     title[NEWS_TITLE_CAP];
    char     summary[NEWS_SUMMARY_CAP];
    time_t   pub_epoch;                    // pubDate 解析后的 epoch,0=解析失败
    int64_t  pub_us;                       // esp_timer 微秒(本地序,同抓取批次内可比)
} news_item_t;

// 抓取+解析+时间筛选。成功返回条数(≥1),失败/无新鲜返回 0。
// items 由调用方提供(栈上 NEWS_MAX_ITEMS 个),函数内只流式读不留全量。
int  news_rss_fetch(news_item_t *items, int max_items);

// 去重:标题与上次播报相同返回 true。首次调用(无历史)返回 false。
bool news_rss_dup_check(const char *title);

// 记上次播报标题(成功后调用;内部存 RAM,重启清零)。
void news_rss_dup_mark(const char *title);
