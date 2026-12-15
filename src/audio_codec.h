/* Every codec decodes one fixed 20 ms frame at a time. */
#ifndef AUDIO_CODEC_H
#define AUDIO_CODEC_H
#include <stddef.h>
#include <stdint.h>

#define FRAME_SAMPLES    320u                     /* 20 ms at 16 kHz */
#define FRAME_PCM_BYTES  (FRAME_SAMPLES * 2u)
#define FRAME_MAX_BYTES  FRAME_PCM_BYTES          /* largest encoded frame (raw PCM) */

enum { CODEC_PCM16 = 0, CODEC_IMA_ADPCM = 1 };

typedef struct { int32_t pred; int32_t index; } codec_state_t;

typedef struct {
    uint16_t frame_bytes;
    void (*reset)(codec_state_t *s);
    void (*decode)(codec_state_t *s, const uint8_t *in, int16_t pcm[FRAME_SAMPLES]);
} audio_codec_t;

const audio_codec_t *audio_codec_get(uint8_t codec_id);   /* NULL if unknown */
#endif
