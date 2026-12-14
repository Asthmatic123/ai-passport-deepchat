// main/magpie_chain.h —— magpie LAN OpenAI 网关配置/请求小逻辑(host 可测)。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define MAGPIE_TIMEOUT_MS 8000

static inline bool magpie_cfg_valid(const char *url, const char *key, const char *model) {
    // 商汤/面壁 等模型名不含 '/',只拒空/空白
    if (!url || !key || !model || !key[0] || !model[0]) return false;
    if (strncmp(url,"http://",7) && strncmp(url,"https://",8)) return false;
    for (const char *p = model; *p; p++) if (*p <= ' ') return false;
    return true;
}
// OpenAI 兼容路径:base 末尾多余 '/' 去掉后固定拼 /v1/chat/completions。
static inline int magpie_chat_url(char *out, size_t cap, const char *base) {
    if (!out || !cap || !base) return -1;
    size_t n=strlen(base); while(n && base[n-1]=='/') n--;
    if(!n || n+22>=cap) return -1;
    int w=snprintf(out,cap,"%.*s/v1/chat/completions",(int)n,base);
    return (w>0&&(size_t)w<cap)?w:-1;
}
// v1.8:任意 OpenAI 兼容端点(base 去尾斜杠 + 固定后缀),ASR/TTS 复用 mgw_url/mgw_key。
static inline int magpie_url(char *out, size_t cap, const char *base, const char *suffix) {
    if (!out || !cap || !base || !suffix) return -1;
    size_t n = strlen(base); while (n && base[n-1] == '/') n--;
    int w = snprintf(out, cap, "%.*s%s", (int)n, base, suffix);
    return (w > 0 && (size_t)w < cap) ? w : -1;
}
// chat 顺序:0=magpie(配置有效时先试),1=SF/DS现有链。用于 host 固化回退语义。
static inline int magpie_chain_order(bool mgw_valid,int idx) {
    if(!mgw_valid) return 1;
    return idx==0?0:1;
}
