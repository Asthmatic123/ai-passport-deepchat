// main/mimo_mp3.h —— MiMo TTS MP3 流解码(纯 C,host 可测)。
// SSE 分片会截断 MP3 帧:这里攒 ~4KB,喂 minimp3 逐帧解,输出 s16le mono 24k。
// 实测 MiMo 固定 24kHz 单声道;若遇到立体声则下混,采样率照解码头回填。
#ifndef MIMO_MP3_H
#define MIMO_MP3_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "minimp3.h"

#define MIMO_MP3_BUF 4096
// ESP32-C3 堆只有 ~80KB 且碎片化严重,15.4KB 单块在 TTS 期间永远申请不到;
// 解码工作区由 mp3dec_alloc_scratch()/mp3dec_free_scratch() 拆成 3 块小 malloc(最大 ~8.5KB)。
#define MIMO_MP3_PCM_SAMPLES 1152      // MPEG-1 max samples/ch; MiMo is MPEG-2 (576) but keep headroom

typedef bool (*mimo_pcm_out_t)(void *arg, const uint8_t *pcm, size_t len);

typedef struct {
    mp3dec_t dec;
    uint8_t buf[MIMO_MP3_BUF];
    size_t len;
    uint32_t rate;
    uint32_t samples;
    uint16_t channels;
    int16_t *pcm;        // caller-owned, MIMO_MP3_PCM_SAMPLES
    uint8_t *scratch;    // caller-owned mp3dec_scratch_t(maindata/grbuf/syn 三块由 caller 单独 malloc)
} mimo_mp3_t;

static inline bool mimo_mp3_init(mimo_mp3_t *m, void *scratch, int16_t *pcm) {
    memset(m, 0, sizeof(*m));
    m->scratch = (uint8_t *)scratch;
    m->pcm = pcm;
    if (!m->scratch || !m->pcm) return false;
    mp3dec_init(&m->dec);
    mp3dec_set_scratch(m->scratch);
    return true;
}

// 喂一段 MP3 字节,解出的 PCM 逐块回调。false = 回调失败(下游停播/abort)。
static inline bool mimo_mp3_feed(mimo_mp3_t *m, const uint8_t *data, size_t n,
                                 mimo_pcm_out_t out, void *arg) {
    while (n) {
        size_t room = MIMO_MP3_BUF - m->len;
        size_t take = n < room ? n : room;
        memcpy(m->buf + m->len, data, take);
        m->len += take;
        data += take;
        n -= take;
        // 等缓冲里至少有 2 个最大帧(2*1441B)再解,保证帧完整;
        // 否则 minimp3 会把缺尾的帧当成残帧跳过,分片流会持续丢帧。
        for (;;) {
            if (m->len < 2890) break;
            mp3dec_frame_info_t info;
            int samples = mp3dec_decode_frame(&m->dec, m->buf, (int)m->len, m->pcm, &info);
            if (info.frame_bytes <= 0) break;
            if (samples > MIMO_MP3_PCM_SAMPLES) samples = 0;   // never overflow the caller buffer
            m->len -= (size_t)info.frame_bytes;
            memmove(m->buf, m->buf + info.frame_bytes, m->len);
            if (samples <= 0) continue;
            m->rate = (uint32_t)info.hz;
            m->channels = (uint16_t)info.channels;
            m->samples += (uint32_t)samples;
            if (info.channels == 2) {
                for (int i = 0; i < samples; i++)
                    m->pcm[i] = (int16_t)(((int32_t)m->pcm[2 * i] + m->pcm[2 * i + 1]) / 2);
            }
            if (!out(arg, (const uint8_t *)m->pcm, (size_t)samples * 2u)) return false;
        }
        if (m->len == MIMO_MP3_BUF) {   // 满且解不出帧:丢 1 字节重同步,防死锁
            memmove(m->buf, m->buf + 1, --m->len);
        }
    }
    return true;
}

// 流结束时把剩余不足 2 帧的尾巴也解掉(可能丢最后几十毫秒,可接受)。
static inline bool mimo_mp3_flush(mimo_mp3_t *m, mimo_pcm_out_t out, void *arg) {
    for (;;) {
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(&m->dec, m->buf, (int)m->len, m->pcm, &info);
        if (info.frame_bytes <= 0 || (size_t)info.frame_bytes > m->len) break;
        m->len -= (size_t)info.frame_bytes;
        memmove(m->buf, m->buf + info.frame_bytes, m->len);
        if (samples <= 0) continue;
        m->rate = (uint32_t)info.hz;
        m->channels = (uint16_t)info.channels;
        m->samples += (uint32_t)samples;
        if (info.channels == 2) {
            for (int i = 0; i < samples; i++)
                m->pcm[i] = (int16_t)(((int32_t)m->pcm[2 * i] + m->pcm[2 * i + 1]) / 2);
        }
        if (!out(arg, (const uint8_t *)m->pcm, (size_t)samples * 2u)) return false;
    }
    return true;
}

#endif // MIMO_MP3_H
