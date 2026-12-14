#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

// item75 SiliconFlow 纯逻辑:key/model 选择与 multipart 帧长拼装。固件/host 共用,零 ESP 依赖。
#define SF_MULTIPART_BOUNDARY "sfb"

static inline bool sf_key_valid(const char *key) {
    size_t n = key ? strlen(key) : 0;
    if (n < 8 || n > 120) return false;
    for (const unsigned char *p = (const unsigned char *)key; *p; p++)
        if (*p < 0x21 || *p > 0x7e) return false;
    return true;
}

static inline bool sf_model_valid(const char *model) {
    size_t n = model ? strlen(model) : 0;
    if (n < 4 || n > 95) return false;
    for (const unsigned char *p = (const unsigned char *)model; *p; p++) {
        const unsigned char c = *p;
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '/' || c == '.' ||
                        c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// 0=无有效 key(回落 DS),1=NVS,2=CONFIG。调用方负责先 trim。
static inline int sf_pick_key_src(const char *nvs_key, const char *cfg_key) {
    if (sf_key_valid(nvs_key)) return 1;
    if (sf_key_valid(cfg_key)) return 2;
    return 0;
}

static inline const char *sf_pick_model(const char *nvs_model, const char *cfg_model, const char *def_model) {
    if (sf_model_valid(nvs_model)) return nvs_model;
    if (sf_model_valid(cfg_model)) return cfg_model;
    return def_model;
}

static inline const char *sf_thinking_disabled_json(void) {
    return ",\"thinking\":{\"type\":\"disabled\"}";
}

// 硅基 Xing 关思考参数(设计决定:默认全关思考)
static inline const char *sf_no_think_json(void) {
    return ",\"enable_thinking\":false";
}

// MiMo 音色白名单:冰糖(默认)/茉莉。进 JSON body,只收定值。
#define MIMO_VOICE_DEF "冰糖"
static inline bool mimo_voice_valid(const char *v) {
    return v && (!strcmp(v, "冰糖") || !strcmp(v, "茉莉"));
}
static inline const char *mimo_voice_pick(const char *v) {
    return mimo_voice_valid(v) ? v : MIMO_VOICE_DEF;
}

// item90 选路纯逻辑:0=sf 1=mb(面壁) 2=sn(商汤) 3=ds 4=lan;ASR 0=sf 1=ds
static inline int sf_llm_pick(const char *v) {
    if (!v) return 0;
    if (!strcmp(v, "mb")) return 1;
    if (!strcmp(v, "sn")) return 2;
    if (!strcmp(v, "ds")) return 3;
    if (!strcmp(v, "lan")) return 4;
    return 1;   // Xing 下线,旧 NVS lprov=sf 回落面壁
}
static inline int sf_asr_pick(const char *v) {
    return (v && !strcmp(v, "ds")) ? 1 : 0;
}

// multipart:第一段 model,第二段 file。返回长度;cap 不足/参数非法返回 0。
static inline size_t sf_multipart_pre(char *out, size_t cap, const char *model, const char *filename) {
    if (!out || !sf_model_valid(model) || !filename || !filename[0]) return 0;
    int n = snprintf(out, cap,
        "--" SF_MULTIPART_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
        "%s\r\n"
        "--" SF_MULTIPART_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n"
        "Content-Type: audio/wav\r\n\r\n",
        model, filename);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

static inline size_t sf_multipart_post(char *out, size_t cap) {
    if (!out) return 0;
    int n = snprintf(out, cap, "\r\n--" SF_MULTIPART_BOUNDARY "--\r\n");
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}
