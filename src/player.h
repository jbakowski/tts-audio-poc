/* Plays one area, one zone and one alarm clip as a single message, through two buffers:
 *   flash -> read-ahead (encoded) -> decode -> PCM ring -> USB
 * player_read_ahead() and player_decode() are the decoder task's work, player_pull() the USB
 * task's. Only read-ahead touches the clip store, so decoding goes on while another task holds it. */
#ifndef PLAYER_H
#define PLAYER_H
#include <stdbool.h>
#include "audio_codec.h"
#include "clip_store.h"

#define PLAYER_CLIPS        ((uint8_t)CLIP_CATEGORIES)
#define READ_AHEAD_BYTES    4096u                        /* 0.5 s of ADPCM */
#define FLASH_READ_BYTES    512u
#define RING_FRAMES         10u                          /* 200 ms */
#define RING_BYTES          (RING_FRAMES * FRAME_PCM_BYTES)

typedef struct {
    uint16_t lead_in_ms;
    uint16_t repeat_gap_ms;
    uint8_t  repeats;                                    /* total number of times played */
} player_config_t;

typedef enum { SEG_LEAD_IN, SEG_CLIP, SEG_SILENCE, SEG_FALLBACK, SEG_DONE } player_segment_t;

typedef struct {
    clip_store_t *store;
    player_config_t cfg;
    clip_reader_t clip[PLAYER_CLIPS];                    /* open for the whole message */
    uint8_t clip_category[PLAYER_CLIPS];                 /* a missing clip leaves no gap */
    uint8_t clip_count;

    /* Flash side: runs ahead of the decoder, across clip boundaries. */
    uint8_t  rd_clip, rd_round;
    uint32_t rd_offset;
    uint8_t  ra[READ_AHEAD_BYTES];
    uint32_t ra_tail, ra_count;

    /* Decoder side. */
    const audio_codec_t *codec;
    codec_state_t state;
    player_segment_t seg;
    uint8_t  clip_now, round;
    uint32_t frames_left;

    /* USB side. */
    uint8_t  ring[RING_BYTES];
    uint32_t ring_tail, ring_count;                      /* shared: only under player_lock() */

    uint32_t missing_clips;                              /* diagnostics */
    uint32_t underrun_bytes;
    bool     read_failed;                                /* message cut short */
} player_t;

/* store may be NULL when the partition cannot be mounted: the fallback tone is played.
 * Opens the clips, which blocks all writes to the store until player_stop().
 * player_t must be zeroed before its first use. */
void player_start(player_t *p, clip_store_t *store, const uint16_t ids[PLAYER_CLIPS],
                  const player_config_t *cfg);
bool player_read_ahead(player_t *p);                     /* one short read; false when there is nothing to do */
bool player_decode(player_t *p);                         /* fills the ring; false when nothing was added */
void player_service(player_t *p);                        /* both, until neither makes progress */
uint32_t player_buffered_ms(player_t *p);                /* PCM ready to send */
/* Fills exactly len bytes (len must be even), adding silence if the ring runs dry. */
void player_pull(player_t *p, uint8_t *out, size_t len);
bool player_finished(const player_t *p);
void player_stop(player_t *p);                           /* after the message, or on hang-up */

/* Guards the ring counters. They do nothing by default; the FreeRTOS build replaces them. */
void player_lock(void);
void player_unlock(void);
#endif
