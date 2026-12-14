// main/chat_meta_scan.h —— Chat completion 响应元信息流式扫描(纯逻辑,可 host 测)。
// 只取 finish_reason 与 usage.completion_tokens_details.reasoning_tokens;
// 逐字节喂入,不占随响应长度增长的缓冲。后出现的同名字段覆盖前值:
// 正文里若巧合提到字段名,末尾真正的 JSON 字段会把它覆盖掉。
#ifndef CHAT_META_SCAN_H
#define CHAT_META_SCAN_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define CHAT_META_FINISH_CAP 32

typedef struct {
    unsigned char fr_key_pos, rt_key_pos;
    unsigned char fr_state, rt_state;      // 0=扫 key 1=等冒号 2=等值开头 3=取值
    unsigned char fr_len;
    unsigned char rt_digits;
    char finish_reason[CHAT_META_FINISH_CAP];
    long reasoning_tokens;                 // -1=未见/非数字
} chat_meta_scan_t;

static inline void chat_meta_scan_reset(chat_meta_scan_t *s) {
    memset(s, 0, sizeof(*s));
    s->reasoning_tokens = -1;
}

static inline bool chat_meta_key_feed(unsigned char *pos, unsigned char c, const char *key) {
    if (c == (unsigned char)key[*pos]) {
        (*pos)++;
        if (key[*pos] == 0) { *pos = 0; return true; }
    } else {
        *pos = (c == '"') ? 1 : 0;
    }
    return false;
}

static inline bool chat_meta_ws(unsigned char c) {
    return c == ' ' || c == '\r' || c == '\n' || c == '\t';
}

static inline void chat_meta_scan_feed(chat_meta_scan_t *s, const void *data, size_t len) {
    static const char K_FR[] = "\"finish_reason\"";
    static const char K_RT[] = "\"reasoning_tokens\"";
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = p[i];

        if (s->fr_state == 0) {
            if (chat_meta_key_feed(&s->fr_key_pos, c, K_FR)) s->fr_state = 1;
        } else if (s->fr_state == 1) {
            if (c == ':') s->fr_state = 2;
            else if (!chat_meta_ws(c)) s->fr_state = 0;
        } else if (s->fr_state == 2) {
            if (c == '"') { s->fr_len = 0; s->finish_reason[0] = 0; s->fr_state = 3; }
            else if (!chat_meta_ws(c)) s->fr_state = 0;
        } else if (s->fr_state == 3) {
            if (c == '"') {
                s->finish_reason[s->fr_len] = 0;
                s->fr_state = 0;           // 继续扫:真字段在后时覆盖正文巧合
            } else if (s->fr_len + 1 < CHAT_META_FINISH_CAP) {
                s->finish_reason[s->fr_len++] = (char)c;
            }
        }

        if (s->rt_state == 0) {
            if (chat_meta_key_feed(&s->rt_key_pos, c, K_RT)) s->rt_state = 1;
        } else if (s->rt_state == 1) {
            if (c == ':') s->rt_state = 2;
            else if (!chat_meta_ws(c)) s->rt_state = 0;
        } else if (s->rt_state == 2) {
            if (c >= '0' && c <= '9') {
                s->reasoning_tokens = (long)(c - '0');
                s->rt_digits = 1;
                s->rt_state = 3;
            } else if (!chat_meta_ws(c)) {
                s->rt_state = 0;           // null/非数字:按未知处理
            }
        } else if (s->rt_state == 3) {
            if (c >= '0' && c <= '9') {
                if (s->reasoning_tokens < 1000000000L / 10)
                    s->reasoning_tokens = s->reasoning_tokens * 10 + (long)(c - '0');
                s->rt_digits++;
            } else {
                s->rt_state = 0;           // 继续扫:usage 末尾真值覆盖正文巧合
            }
        }
    }
}

#endif // CHAT_META_SCAN_H
