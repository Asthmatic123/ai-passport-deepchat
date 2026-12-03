// tests/test_chat_meta_scan.c —— chat_meta_scan 纯逻辑 host 自测:
// finish_reason/reasoning_tokens 跨块扫描、空白容错、正文巧合字段由末尾真字段覆盖。
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../main/chat_meta_scan.h"

static void feed_bytes(chat_meta_scan_t *s, const char *js) {
    for (size_t i = 0; js[i]; i++) chat_meta_scan_feed(s, js + i, 1);
}

int main(void) {
    const char *compact =
        "{\"id\":\"x\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\",\"content\":\"\"},"
        "\"finish_reason\":\"length\"}],\"usage\":{\"completion_tokens\":800,"
        "\"completion_tokens_details\":{\"reasoning_tokens\":800}}}";
    const char *spaced =
        "{\n  \"choices\": [ { \"message\": { \"content\": \"你好\" },\n"
        "    \"finish_reason\" : \"stop\" } ],\n"
        "  \"usage\": { \"completion_tokens_details\": { \"reasoning_tokens\" : 17 } }\n}";
    const char *decoy =
        "{\"choices\":[{\"message\":{\"content\":\"他提到 \\\"finish_reason\\\":\\\"length\\\" 和 "
        "\\\"reasoning_tokens\\\":999 只是正文\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"completion_tokens_details\":{\"reasoning_tokens\":23}}}";

    chat_meta_scan_t s;

    chat_meta_scan_reset(&s);
    chat_meta_scan_feed(&s, compact, strlen(compact));
    assert(!strcmp(s.finish_reason, "length"));
    assert(s.reasoning_tokens == 800);

    // 逐字节跨块:key、冒号、引号、数字被切开也必须一样
    chat_meta_scan_reset(&s);
    feed_bytes(&s, compact);
    assert(!strcmp(s.finish_reason, "length"));
    assert(s.reasoning_tokens == 800);

    chat_meta_scan_reset(&s);
    feed_bytes(&s, spaced);
    assert(!strcmp(s.finish_reason, "stop"));
    assert(s.reasoning_tokens == 17);

    // 正文中的转义字段是诱饵;后出现的真正 JSON 字段必须覆盖它
    chat_meta_scan_reset(&s);
    feed_bytes(&s, decoy);
    assert(!strcmp(s.finish_reason, "stop"));
    assert(s.reasoning_tokens == 23);

    chat_meta_scan_reset(&s);
    feed_bytes(&s, "{\"choices\":[{\"message\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}");
    assert(!strcmp(s.finish_reason, "stop"));
    assert(s.reasoning_tokens == -1);

    printf("chat meta scan tests: PASS\n");
    return 0;
}
