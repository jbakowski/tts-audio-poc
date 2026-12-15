#include "audio_codec.h"

static const int16_t step_tab[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80,
    88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598,
    658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289,
    16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
static const int8_t index_tab[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

static void state_reset(codec_state_t *s) { s->pred = 0; s->index = 0; }

static int16_t ima_step(codec_state_t *s, uint8_t nibble)
{
    int32_t step = step_tab[s->index];
    int32_t diff = ((2 * (nibble & 7) + 1) * step) >> 3;

    s->pred += (nibble & 8) ? -diff : diff;
    if (s->pred >  32767) s->pred =  32767;
    if (s->pred < -32768) s->pred = -32768;
    s->index += index_tab[nibble & 7];
    if (s->index < 0)  s->index = 0;
    if (s->index > 88) s->index = 88;
    return (int16_t)s->pred;
}

static void ima_decode(codec_state_t *s, const uint8_t *in, int16_t pcm[FRAME_SAMPLES])
{
    for (size_t i = 0; i < FRAME_SAMPLES / 2; i++) {
        pcm[2 * i]     = ima_step(s, in[i] & 15);      /* low nibble first */
        pcm[2 * i + 1] = ima_step(s, in[i] >> 4);
    }
}

static void pcm_decode(codec_state_t *s, const uint8_t *in, int16_t pcm[FRAME_SAMPLES])
{
    (void)s;
    for (size_t i = 0; i < FRAME_SAMPLES; i++)
        pcm[i] = (int16_t)(uint16_t)(in[2 * i] | (in[2 * i + 1] << 8));
}

const audio_codec_t *audio_codec_get(uint8_t codec_id)
{
    static const audio_codec_t pcm = { FRAME_PCM_BYTES, state_reset, pcm_decode };
    static const audio_codec_t ima = { FRAME_SAMPLES / 2, state_reset, ima_decode };
    switch (codec_id) {
    case CODEC_PCM16:     return &pcm;
    case CODEC_IMA_ADPCM: return &ima;
    default:              return NULL;
    }
}
