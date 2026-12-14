// minimp3 implementation unit. Single TU so the decoder is compiled once.
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"
#include <stdlib.h>

mp3dec_scratch_t *mp3dec_scratch_ptr = 0;

void mp3dec_set_scratch(void *scratch) { mp3dec_scratch_ptr = (mp3dec_scratch_t *)scratch; }

void *mp3dec_alloc_scratch(void) {
    mp3dec_scratch_t *s = malloc(sizeof *s);
    if (!s) return NULL;
    /* 大到小:碎片堆里先抢最大块,否则小块把唯一的大洞切碎(实测 maxblk=12K 仍 alloc fail) */
    s->syn = malloc((18+15)*64*sizeof(float));
    s->grbuf = malloc(2*576*sizeof(float));
    s->maindata = malloc(MAX_BITRESERVOIR_BYTES + MAX_L3_FRAME_PAYLOAD_BYTES);
    if (!s->maindata || !s->grbuf || !s->syn) { mp3dec_free_scratch(s); return NULL; }
    return s;
}

void mp3dec_free_scratch(void *scratch) {
    mp3dec_scratch_t *s = (mp3dec_scratch_t *)scratch;
    if (!s) return;
    free(s->maindata); free(s->grbuf); free(s->syn); free(s);
}
