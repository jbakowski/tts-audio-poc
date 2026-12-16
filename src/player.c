#include "player.h"
#include <string.h>
#include "flash_if.h"

#define MS_TO_FRAMES(ms)  (((uint32_t)(ms) + 19u) / 20u)
#define FALLBACK_FRAMES   100u

__attribute__((weak)) void player_lock(void) {}
__attribute__((weak)) void player_unlock(void) {}

static void enter_clip(player_t *p, uint8_t i)
{
    p->seg = SEG_CLIP;
    p->clip_now = i;
    p->frames_left = p->clip[i].hdr.frame_count;
    p->codec = audio_codec_get(p->clip[i].hdr.codec_id);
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
            p->frames_left = MS_TO_FRAMES(p->clip[p->clip_now].hdr.gap_after_ms);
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

void player_start(player_t *p, clip_store_t *store, const uint16_t ids[PLAYER_CLIPS],
                  const player_config_t *cfg)
{
    player_stop(p);
    memset(p, 0, sizeof *p);
    p->store = store;
    p->cfg = *cfg;
    if (p->cfg.repeats == 0) p->cfg.repeats = 1;

    for (uint8_t i = 0; i < PLAYER_CLIPS; i++) {
        clip_reader_t *r = &p->clip[p->clip_count];
        if (store && clip_open(store, r, i, ids[i]) == STORE_OK) {
            if (clip_check(store, r) == STORE_OK) { p->clip_category[p->clip_count++] = i; continue; }
            clip_close(store, r);                        /* a bad clip is skipped */
        }
        p->missing_clips++;
    }
    p->seg = SEG_LEAD_IN;
    p->frames_left = MS_TO_FRAMES(cfg->lead_in_ms);
}

void player_stop(player_t *p)
{
    for (uint8_t i = 0; i < PLAYER_CLIPS; i++) clip_close(p->store, &p->clip[i]);
}

/* One short read per call, so other users of the bus get a turn. */
bool player_read_ahead(player_t *p)
{
    if (p->clip_count == 0 || p->rd_round >= p->cfg.repeats || p->read_failed) return false;
    if (flash_is_busy()) return false;                   /* never start a read that would wait */

    clip_reader_t *r = &p->clip[p->rd_clip];
    uint32_t head = (p->ra_tail + p->ra_count) % READ_AHEAD_BYTES;
    uint32_t n = READ_AHEAD_BYTES - p->ra_count;
    uint32_t left = r->audio_bytes - p->rd_offset;
    if (n > left) n = left;
    if (n > READ_AHEAD_BYTES - head) n = READ_AHEAD_BYTES - head;
    if (n > FLASH_READ_BYTES) n = FLASH_READ_BYTES;
    if (n == 0) return false;

    if (clip_read(p->store, r, p->ra + head, n) != STORE_OK) {
        p->read_failed = true;                           /* littlefs caches are unreliable now: do not retry */
        return false;
    }
    p->ra_count += n;
    p->rd_offset += n;
    if (p->rd_offset == r->audio_bytes) {
        p->rd_offset = 0;
        if (clip_rewind(p->store, r) != STORE_OK) p->read_failed = true;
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
        if (p->ra_count < n) {
            if (p->read_failed) { p->seg = SEG_DONE; p->frames_left = 0; }
            return false;
        }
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

bool player_decode(player_t *p)
{
    int16_t pcm[FRAME_SAMPLES];
    bool progress = false;
    for (;;) {
        player_lock();
        const uint32_t room = RING_BYTES - p->ring_count;
        const uint32_t head = (p->ring_tail + p->ring_count) % RING_BYTES;      /* pulls do not move it */
        player_unlock();
        if (room < FRAME_PCM_BYTES || !decode_frame(p, pcm)) return progress;

        /* The USB side may pull partial frames, so a frame can wrap. */
        const uint32_t first = RING_BYTES - head < FRAME_PCM_BYTES ? RING_BYTES - head : FRAME_PCM_BYTES;
        memcpy(p->ring + head, pcm, first);
        memcpy(p->ring, (uint8_t *)pcm + first, FRAME_PCM_BYTES - first);
        player_lock();
        p->ring_count += FRAME_PCM_BYTES;
        player_unlock();
        progress = true;
    }
}

void player_service(player_t *p)
{
    bool progress;
    do {
        progress = player_read_ahead(p);
        progress |= player_decode(p);
    } while (progress);
}

void player_pull(player_t *p, uint8_t *out, size_t len)
{
    player_lock();
    const uint32_t n = len < p->ring_count ? (uint32_t)len : p->ring_count;
    const uint32_t tail = p->ring_tail;
    const bool done = p->seg == SEG_DONE;
    player_unlock();

    const uint32_t first = RING_BYTES - tail < n ? RING_BYTES - tail : n;
    memcpy(out, p->ring + tail, first);
    memcpy(out + first, p->ring, n - first);
    player_lock();
    p->ring_tail = (tail + n) % RING_BYTES;
    p->ring_count -= n;
    if (n < len && !done) p->underrun_bytes += (uint32_t)(len - n);
    player_unlock();
    if (n < len) memset(out + n, 0, len - n);
}

uint32_t player_buffered_ms(player_t *p)
{
    player_lock();
    const uint32_t n = p->ring_count;
    player_unlock();
    return n / 32u;
}

bool player_finished(const player_t *p)
{
    return p->seg == SEG_DONE && p->ring_count == 0;
}
