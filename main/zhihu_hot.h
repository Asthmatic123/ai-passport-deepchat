// main/zhihu_hot.h —— item98 知乎热榜(试做):RSS 抓取 + 去重(已播标题存 NVS)
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define ZH_MAX_ITEMS   5      // 取前 5 条备用(选条只用前 2)
#define ZH_TITLE_CAP   96     // 标题(UTF-8 字节)
#define ZH_SUM_CAP     384    // 摘要(剥标签/解实体后)

typedef struct {
    char title[ZH_TITLE_CAP];
    char summary[ZH_SUM_CAP];
} zhihu_item_t;

// 抓取 https://hub.slarker.me/zhihu/hot 并解析前 max_items 条(流式,够数即停)。
// 返回条数,失败/0 条返回 0。
int zhihu_fetch(zhihu_item_t *items, int max_items);

// 已播去重:NVS 键 ztitles,最近 5 条,每条 ≤96B,重启不清。
bool zhihu_seen(const char *title);
void zhihu_mark(const char *title);   // 成功选中后调用(入队头,超 5 条丢最旧)
