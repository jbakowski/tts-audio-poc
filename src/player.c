#include "player.h"
#include <string.h>
#include "flash_if.h"

#define MS_TO_FRAMES(ms)  (((uint32_t)(ms) + 19u) / 20u)
#define FALLBACK_FRAMES   100u

static uint32_t clip_bytes(const player_t *p, uint8_t i)
{
    return (uint32_t)p->clip[i].frame_count * p->codec->frame_bytes;
}

static void enter_clip(player_t *p, uint8_t i)
{
    p->seg = SEG_CLIP;
    p->clip_now = i;
    p->frames_left = p->clip[i].frame_count;
    p->codec->reset(&p->state);
}

static void next_segment(player_t *p)
{
    switch (p->seg) {
    case SEG_LEAD_IN:
        if (p->clip_count) { enter_clip(p, 0); return; }
        p->seg = SEG_FALLBACK;
        p->frames_left = FALLBACK_FRAMES;
        return;
    case SEG_CLIP:
        if (p->clip_now + 1u < p->clip_count) {
            p->seg = SEG_SILENCE;
            p->frames_left = MS_TO_FRAMES(p->clip[p->clip_now].gap_after_ms);
        } else if (p->round + 1u < p->cfg.repeats) {
            p->seg = SEG_SILENCE;
            p->frames_left = MS_TO_FRAMES(p->cfg.repeat_gap_ms);
        } else {
            p->seg = SEG_DONE;
        }
        return;
    case SEG_SILENCE:
        if (p->clip_now + 1u < p->clip_count) {
            enter_clip(p, (uint8_t)(p->clip_now + 1u));
        } else {
            p->round++;
            enter_clip(p, 0);
        }
        return;
    default:
        p->seg = SEG_DONE;
    }
}

void player_start(player_t *p, const audio_lib_t *lib, const uint16_t ids[PLAYER_CLIPS],
                  const player_config_t *cfg)
{
    memset(p, 0, sizeof *p);
    p->lib = lib;
    p->cfg = *cfg;
    if (p->cfg.repeats == 0) p->cfg.repeats = 1;
    if (lib) p->codec = audio_codec_get(lib->hdr.codec_id);

    for (uint8_t i = 0; i < PLAYER_CLIPS; i++) {
        audio_entry_t e;
        if (lib && audio_lib_find(lib, (uint8_t)('A' + i), ids[i], &e) == LIB_OK &&
            audio_lib_check_clip(lib, &e) == LIB_OK)
            p->clip[p->clip_count++] = e;                /* a bad clip is skipped */
        else
            p->missing_clips++;
    }
    p->seg = SEG_LEAD_IN;
    p->frames_left = MS_TO_FRAMES(cfg->lead_in_ms);
}

/* One short flash read per call, so other users of the bus get a turn. */
static bool read_ahead(player_t *p)
{
    if (p->clip_count == 0 || p->rd_round >= p->cfg.repeats) return false;

    uint32_t head = (p->ra_tail + p->ra_count) % READ_AHEAD_BYTES;
    uint32_t n = READ_AHEAD_BYTES - p->ra_count;
    uint32_t left = clip_bytes(p, p->rd_clip) - p->rd_offset;
    if (n > left) n = left;
    if (n > READ_AHEAD_BYTES - head) n = READ_AHEAD_BYTES - head;
    if (n > FLASH_READ_BYTES) n = FLASH_READ_BYTES;
    if (n == 0) return false;

    flash_status_t st = flash_read(p->lib->audio_addr + p->clip[p->rd_clip].offset + p->rd_offset,
                                   p->ra + head, n);
    if (st != FLASH_OK) {
        if (st == FLASH_ERROR) p->flash_errors++;
        return false;                                    /* try again on the next call */
    }
    p->ra_count += n;
    p->rd_offset += n;
    if (p->rd_offset == clip_bytes(p, p->rd_clip)) {
        p->rd_offset = 0;
        if (++p->rd_clip == p->clip_count) { p->rd_clip = 0; p->rd_round++; }
    }
    return true;
}

static bool decode_frame(player_t *p, int16_t pcm[FRAME_SAMPLES])
{
    while (p->frames_left == 0 && p->seg != SEG_DONE) next_segment(p);

    switch (p->seg) {
    case SEG_LEAD_IN:
    case SEG_SILENCE:
        memset(pcm, 0, FRAME_PCM_BYTES);
        break;
    case SEG_FALLBACK:                                   /* 500 Hz beeps, 200 ms on / 200 ms off */
        for (uint32_t i = 0; i < FRAME_SAMPLES; i++)
            pcm[i] = (p->frames_left / 10u) % 2u ? ((i / 16u) % 2u ? 4000 : -4000) : 0;
        break;
    case SEG_CLIP: {
        uint8_t in[FRAME_MAX_BYTES];
        uint32_t n = p->codec->frame_bytes;
        if (p->ra_count < n) return false;
        for (uint32_t i = 0; i < n; i++) in[i] = p->ra[(p->ra_tail + i) % READ_AHEAD_BYTES];
        p->ra_tail = (p->ra_tail + n) % READ_AHEAD_BYTES;
        p->ra_count -= n;
        p->codec->decode(&p->state, in, pcm);
        break;
    }
    default:
        return false;
    }
    p->frames_left--;
    return true;
}

void player_service(player_t *p)
{
    int16_t pcm[FRAME_SAMPLES];
    bool progress;
    do {
        progress = read_ahead(p);
        while (RING_BYTES - p->ring_count >= FRAME_PCM_BYTES && decode_frame(p, pcm)) {
            /* The USB side may pull partial frames, so a frame can wrap. */
            uint32_t head = (p->ring_tail + p->ring_count) % RING_BYTES;
            uint32_t first = RING_BYTES - head < FRAME_PCM_BYTES ? RING_BYTES - head : FRAME_PCM_BYTES;
            memcpy(p->ring + head, pcm, first);
            memcpy(p->ring, (uint8_t *)pcm + first, FRAME_PCM_BYTES - first);
            p->ring_count += FRAME_PCM_BYTES;
            progress = true;
        }
    } while (progress);
}

void player_pull(player_t *p, uint8_t *out, size_t len)
{
    uint32_t n = len < p->ring_count ? (uint32_t)len : p->ring_count;
    uint32_t first = RING_BYTES - p->ring_tail < n ? RING_BYTES - p->ring_tail : n;
    bool done = p->seg == SEG_DONE;

    memcpy(out, p->ring + p->ring_tail, first);
    memcpy(out + first, p->ring, n - first);
    p->ring_tail = (p->ring_tail + n) % RING_BYTES;
    p->ring_count -= n;
    if (n < len) {
        memset(out + n, 0, len - n);
        if (!done) p->underrun_bytes += (uint32_t)(len - n);
    }
}

bool player_finished(const player_t *p)
{
    return p->seg == SEG_DONE && p->ring_count == 0;
}
