#include "sf_chain.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    assert(sf_key_valid("sk-abcdef123456"));
    assert(!sf_key_valid(""));
    assert(!sf_key_valid("short"));
    assert(!sf_key_valid("sk-abc\r\nInjected: yes"));
    assert(sf_pick_key_src("sk-nvs123456", "sk-cfg123456") == 1);
    assert(sf_pick_key_src("bad key", "sk-cfg123456") == 2);
    assert(sf_pick_key_src("", "") == 0);

    assert(sf_model_valid("XingChenAGI/XingChenASR-V3.2"));
    assert(sf_model_valid("Qwen/Qwen2.5-7B-Instruct"));
    assert(!sf_model_valid("bad\"model"));
    assert(sf_pick_model("Org/NVS-Model", "Org/Cfg-Model", "Org/Default") != NULL);
    assert(!strcmp(sf_pick_model("Org/NVS-Model", "Org/Cfg-Model", "Org/Default"), "Org/NVS-Model"));
    assert(!strcmp(sf_pick_model("bad model", "Org/Cfg-Model", "Org/Default"), "Org/Cfg-Model"));
    assert(!strcmp(sf_pick_model("", "bad model", "Org/Default"), "Org/Default"));

    char pre[256], post[32];
    size_t pl = sf_multipart_pre(pre, sizeof(pre), "XingChenAGI/XingChenASR-V3.2", "u.wav");
    size_t tl = sf_multipart_post(post, sizeof(post));
    assert(pl > 0 && tl > 0);
    assert(strstr(pre, "name=\"model\"\r\n\r\nXingChenAGI/XingChenASR-V3.2\r\n") != NULL);
    assert(strstr(pre, "name=\"file\"; filename=\"u.wav\"") != NULL);
    assert(strstr(pre, "Content-Type: audio/wav\r\n\r\n") != NULL);
    assert(!strcmp(post, "\r\n--sfb--\r\n"));
    size_t wav_len = 44 + 32000;
    size_t total = pl + wav_len + tl;
    assert(total == strlen(pre) + wav_len + strlen(post));
    assert(sf_multipart_pre(pre, 16, "XingChenAGI/XingChenASR-V3.2", "u.wav") == 0);

    assert(!strcmp(sf_thinking_disabled_json(), ",\"thinking\":{\"type\":\"disabled\"}"));
    assert(!strcmp(sf_no_think_json(), ",\"enable_thinking\":false"));
    assert(mimo_voice_valid("冰糖") && mimo_voice_valid("茉莉"));
    assert(!mimo_voice_valid("bingtang"));
    assert(!strcmp(mimo_voice_pick(NULL), "冰糖"));
    assert(!strcmp(mimo_voice_pick("茉莉"), "茉莉"));
    assert(!strcmp(mimo_voice_pick("x"), "冰糖"));
    assert(sf_llm_pick("mb") == 1 && sf_llm_pick("sn") == 2 && sf_llm_pick("ds") == 3 && sf_llm_pick("lan") == 4);
    assert(sf_llm_pick("sf") == 0 && sf_llm_pick("") == 0 && sf_llm_pick(NULL) == 0);
    assert(sf_asr_pick("ds") == 1 && sf_asr_pick("sf") == 0 && sf_asr_pick(NULL) == 0);
    char tail[160];
    snprintf(tail, sizeof(tail), "\"stream\":false,\"max_tokens\":%d%s}", 800, sf_thinking_disabled_json());
    assert(!strcmp(tail, "\"stream\":false,\"max_tokens\":800,\"thinking\":{\"type\":\"disabled\"}}"));
    puts("sf chain tests: PASS");
    return 0;
}
