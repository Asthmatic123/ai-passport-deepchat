// main/mimo_stream_parse.h —— MiMo TTS PCM SSE/base64 流式解析(纯逻辑,可 host 测)。
// audio.format=pcm 后,每个 SSE audio.data base64 解出的即是连续裸 PCM(s16le),直接送播放 sink。
// 不整行缓存:TCP 任意切块逐字节喂入;无 WAV/RIFF 解析,也不再逐块淡化(连续流不需要)。
#ifndef MIMO_STREAM_PARSE_H
#define MIMO_STREAM_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef bool (*mimo_pcm_sink_t)(void *arg, const uint8_t *pcm, size_t len);

// ── base64 增量解码:支持省略 padding,拒绝坏字符/错位 padding ──
typedef struct {
    uint8_t q[4];
    uint8_t n;
    uint8_t pad;
    uint8_t pad_start;
    size_t in_chars;
    bool ended;
    bool error;
} mimo_b64_t;

static inline void mimo_b64_reset(mimo_b64_t *b) {
    memset(b, 0, sizeof(*b));
    b->pad_start = 255;
}

static inline int mimo_b64_val(uint8_t c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static inline bool mimo_b64_ws(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline bool mimo_b64_feed(mimo_b64_t *b, uint8_t c, uint8_t out[3], size_t *outlen) {
    *outlen = 0;
    if (b->error) return false;
    if (mimo_b64_ws(c)) return true;
    b->in_chars++;
    int v = (c == '=') ? 0 : mimo_b64_val(c);
    if (c == '=') {
        if (b->n < 2 || b->n >= 4) {
            b->error = true;
            return false;
        }
        if (b->pad == 0) b->pad_start = b->n;
        b->pad++;
        b->ended = true;
    } else {
        if (v < 0 || b->ended) {
            b->error = true;
            return false;
        }
    }
    b->q[b->n++] = (uint8_t)v;
    if (b->n == 4) {
        if (b->pad > 2 ||
            (b->pad == 1 && b->pad_start != 3) ||
            (b->pad == 2 && b->pad_start != 2)) {
            b->error = true;
            return false;
        }
        uint32_t x = ((uint32_t)b->q[0] << 18) | ((uint32_t)b->q[1] << 12) |
                     ((uint32_t)b->q[2] << 6) | b->q[3];
        out[0] = (uint8_t)(x >> 16);
        out[1] = (uint8_t)(x >> 8);
        out[2] = (uint8_t)x;
        *outlen = 3 - b->pad;
        b->n = 0;
        b->pad = 0;
        b->pad_start = 255;
    }
    return true;
}

static inline bool mimo_b64_finish(mimo_b64_t *b, uint8_t out[2], size_t *outlen) {
    *outlen = 0;
    if (b->error || b->n == 1 || (b->ended && b->n)) return false;
    if (!b->n) return true;
    uint32_t x = ((uint32_t)b->q[0] << 18) | ((uint32_t)b->q[1] << 12);
    if (b->n == 3) x |= (uint32_t)b->q[2] << 6;
    out[0] = (uint8_t)(x >> 16);
    if (b->n == 3) out[1] = (uint8_t)(x >> 8);
    *outlen = (size_t)b->n - 1;
    b->n = 0;
    return true;
}

// ── SSE data: 行增量解析:不重拼整行,跨 TCP 边界天然安全 ──
enum {
    ML_START = 0,
    ML_PREFIX,
    ML_IGNORE,
    ML_PAYLOAD,
};

enum {
    MJ_SCAN = 0,
    MJ_STRING,
    MJ_STRING_ESC,
    MJ_AFTER_STRING,
    MJ_DATA_COLON,
    MJ_ERROR_COLON,
    MJ_ERROR_NULL,
    MJ_B64,
};

typedef struct {
    uint8_t line_state;
    uint8_t prefix_pos;
    uint8_t head_len;
    bool payload_started;
    char head[8];
    uint8_t jstate;
    uint8_t tok_len;
    bool tok_data;
    bool tok_error;
    uint8_t err_null_pos;
    mimo_b64_t b64;
    mimo_pcm_sink_t sink;
    void *sink_arg;
    uint8_t pcm[512];
    size_t pcm_len;
    bool in_piece;
    bool api_error;
    bool parse_error;
    bool done;
    unsigned pieces;
    size_t piece_bytes;
    size_t pcm_bytes;
} mimo_sse_t;

static inline bool mimo_json_ws(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline void mimo_sse_json_reset(mimo_sse_t *p) {
    p->jstate = MJ_SCAN;
    p->tok_len = 0;
    p->tok_data = p->tok_error = false;
    p->err_null_pos = 0;
}

static inline void mimo_sse_init(mimo_sse_t *p, mimo_pcm_sink_t sink, void *sink_arg) {
    memset(p, 0, sizeof(*p));
    p->line_state = ML_START;
    mimo_sse_json_reset(p);
    p->sink = sink;
    p->sink_arg = sink_arg;
    mimo_b64_reset(&p->b64);
}

static inline void mimo_sse_new_token(mimo_sse_t *p) {
    p->tok_len = 0;
    p->tok_data = true;
    p->tok_error = true;
}

static inline void mimo_sse_token_byte(mimo_sse_t *p, uint8_t c) {
    static const char K_DATA[] = "data";
    static const char K_ERROR[] = "error";
    if (p->tok_len >= 240) {
        p->tok_data = p->tok_error = false;
        return;
    }
    if (p->tok_len >= sizeof(K_DATA) - 1 || c != (uint8_t)K_DATA[p->tok_len]) p->tok_data = false;
    if (p->tok_len >= sizeof(K_ERROR) - 1 || c != (uint8_t)K_ERROR[p->tok_len]) p->tok_error = false;
    p->tok_len++;
}

static inline bool mimo_sse_pcm_flush(mimo_sse_t *p) {
    if (!p->pcm_len) return true;
    if (!p->sink || !p->sink(p->sink_arg, p->pcm, p->pcm_len)) return false;
    p->pcm_len = 0;
    return true;
}

static inline bool mimo_sse_pcm_emit(mimo_sse_t *p, const uint8_t *data, size_t len) {
    while (len) {
        size_t room = sizeof(p->pcm) - p->pcm_len;
        size_t n = len < room ? len : room;
        memcpy(p->pcm + p->pcm_len, data, n);
        p->pcm_len += n;
        data += n;
        len -= n;
        if (p->pcm_len == sizeof(p->pcm) && !mimo_sse_pcm_flush(p)) return false;
    }
    return true;
}

static inline bool mimo_sse_finish_piece(mimo_sse_t *p) {
    if (!p->b64.in_chars) {          // data:"" 是无音频 delta,跳过不算错
        p->in_piece = false;
        p->jstate = MJ_SCAN;
        return true;
    }
    uint8_t tail[2];
    size_t tail_len = 0;
    bool ok = mimo_b64_finish(&p->b64, tail, &tail_len);
    if (ok && tail_len) {
        p->piece_bytes += tail_len;
        ok = mimo_sse_pcm_emit(p, tail, tail_len);
    }
    if (ok) ok = mimo_sse_pcm_flush(p);
    if (!ok) {
        p->parse_error = true;
        return false;
    }
    p->pieces++;
    p->pcm_bytes += p->piece_bytes;
    p->in_piece = false;
    p->jstate = MJ_SCAN;
    return true;
}

static inline bool mimo_sse_json_byte(mimo_sse_t *p, uint8_t c) {
    switch (p->jstate) {
    case MJ_SCAN:
        if (c == '"') {
            mimo_sse_new_token(p);
            p->jstate = MJ_STRING;
        }
        return true;
    case MJ_STRING:
        if (c == '\\') {
            p->jstate = MJ_STRING_ESC;
        } else if (c == '"') {
            p->jstate = MJ_AFTER_STRING;
        } else {
            mimo_sse_token_byte(p, c);
        }
        return true;
    case MJ_STRING_ESC:
        p->tok_data = p->tok_error = false;   // 转义串不当键名解析
        p->jstate = MJ_STRING;
        return true;
    case MJ_AFTER_STRING:
        if (mimo_json_ws(c)) return true;
        if (c == ':' && p->tok_data && p->tok_len == 4) {
            p->jstate = MJ_DATA_COLON;
        } else if (c == ':' && p->tok_error && p->tok_len == 5) {
            p->jstate = MJ_ERROR_COLON;
        } else {
            p->jstate = MJ_SCAN;
            if (c == '"') {
                mimo_sse_new_token(p);
                p->jstate = MJ_STRING;
            }
        }
        return true;
    case MJ_DATA_COLON:
        if (mimo_json_ws(c)) return true;
        if (c == '"') {
            mimo_b64_reset(&p->b64);
            p->piece_bytes = 0;
            p->in_piece = true;
            p->jstate = MJ_B64;
        } else {
            p->jstate = MJ_SCAN;              // data:null/缺省:无音频 delta
        }
        return true;
    case MJ_ERROR_COLON:
        if (mimo_json_ws(c)) return true;
        if (c == 'n') {
            p->err_null_pos = 1;              // 已吃 n,继续验 ull
            p->jstate = MJ_ERROR_NULL;
        } else {
            p->api_error = true;              // 非 null 的 error:服务端明确报错
            p->jstate = MJ_SCAN;
        }
        return true;
    case MJ_ERROR_NULL: {
        static const char FULL[] = "null";
        if (p->err_null_pos < 4 && c == (uint8_t)FULL[p->err_null_pos]) {
            p->err_null_pos++;
            if (p->err_null_pos == 4) p->jstate = MJ_SCAN;
        } else {
            p->parse_error = true;
            return false;
        }
        return true;
    }
    case MJ_B64:
        if (c == '"') return mimo_sse_finish_piece(p);
        if (c == '\\') {
            p->parse_error = true;            // base64 不应含 JSON 转义
            return false;
        }
        {
            uint8_t dec[3];
            size_t dec_len = 0;
            if (!mimo_b64_feed(&p->b64, c, dec, &dec_len) ||
                (dec_len && !mimo_sse_pcm_emit(p, dec, dec_len))) {
                p->parse_error = true;
                return false;
            }
            p->piece_bytes += dec_len;
        }
        return true;
    default:
        p->parse_error = true;
        return false;
    }
}

static inline void mimo_sse_end_line(mimo_sse_t *p) {
    char tmp[9];
    size_t n = p->head_len < 8 ? p->head_len : 8;
    memcpy(tmp, p->head, n);
    tmp[n] = 0;
    size_t a = 0;
    while (tmp[a] == ' ' || tmp[a] == '\t') a++;
    size_t z = strlen(tmp + a);
    while (z && (tmp[a + z - 1] == ' ' || tmp[a + z - 1] == '\t')) tmp[a + --z] = 0;
    if (!strcmp(tmp + a, "[DONE]")) p->done = true;
    // 有效 JSON 行结束时扫描器应已回到串外。半路在字符串/base64/冒号后=行被截断。
    if (p->jstate != MJ_SCAN) p->parse_error = true;
}

static inline bool mimo_sse_feed(mimo_sse_t *p, const void *data, size_t len) {
    static const char PREFIX[] = "data:";
    const uint8_t *in = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = in[i];
        if (p->parse_error) return false;
        if (p->api_error || p->done) break;
        if (c == '\r' || c == '\n') {
            if (p->line_state == ML_PAYLOAD) mimo_sse_end_line(p);
            p->line_state = ML_START;
            p->prefix_pos = 0;
            p->head_len = 0;
            p->payload_started = false;
            continue;
        }
        switch (p->line_state) {
        case ML_START:
            if (c == 'd') {
                p->line_state = ML_PREFIX;
                p->prefix_pos = 1;
            } else {
                p->line_state = ML_IGNORE;
            }
            break;
        case ML_PREFIX:
            if (p->prefix_pos < sizeof(PREFIX) - 1 && c == (uint8_t)PREFIX[p->prefix_pos]) {
                p->prefix_pos++;
                if (p->prefix_pos == sizeof(PREFIX) - 1) {
                    p->line_state = ML_PAYLOAD;
                    p->head_len = 0;
                    p->payload_started = false;
                    mimo_sse_json_reset(p);
                }
            } else {
                p->line_state = ML_IGNORE;
            }
            break;
        case ML_IGNORE:
            break;
        case ML_PAYLOAD:
            if (p->head_len < sizeof(p->head)) p->head[p->head_len++] = (char)c;
            if (!p->payload_started) {
                p->payload_started = true;
                if (c == ' ' || c == '\t') break;   // SSE 规范允许 data: 后一个空格
            }
            if (!mimo_sse_json_byte(p, c)) return false;
            break;
        default:
            p->parse_error = true;
            return false;
        }
    }
    return !p->parse_error;
}

static inline bool mimo_sse_finish(mimo_sse_t *p) {
    if (p->line_state == ML_PAYLOAD) mimo_sse_end_line(p);
    return !p->parse_error;
}

#endif // MIMO_STREAM_PARSE_H
