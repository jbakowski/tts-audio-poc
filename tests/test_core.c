/* Core tests: clip store on littlefs, power cuts, flash stalls, decoder, player timing. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "clip_set.h"
#include "crc32.h"
#include "flash_sim.h"
#include "player.h"

static int checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

#define BLOCKS (CLIP_PART_SIZE / FLASH_SECTOR_SIZE)
static const uint16_t ids[3] = { 1, 1, 1 };
static const player_config_t one = { .lead_in_ms = 1000, .repeat_gap_ms = 1500, .repeats = 1 };
static clip_store_t store;
static player_t player;

/* ---- helpers ---- */

typedef struct { clip_header_t hdr; uint8_t data[20u * 50u * 640u]; uint32_t len; } clip_t;

static const clip_t *make_clip(uint32_t seed, uint32_t frames, uint8_t codec)
{
    static clip_t c;
    uint32_t x = seed * 2654435761u + 1u;
    c.hdr = (clip_header_t){ CLIP_MAGIC, CLIP_VERSION, codec, 200, frames, "test clip", 0 };
    c.len = frames * audio_codec_get(codec)->frame_bytes;
    for (uint32_t i = 0; i < c.len; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; c.data[i] = (uint8_t)x; }
    c.hdr.crc32 = crc32_update(crc32_update(0, &c.hdr, offsetof(clip_header_t, crc32)), c.data, c.len);
    return &c;
}

static store_status_t put(uint8_t category, uint16_t id, const clip_t *c)
{
    store_status_t st = clip_put_begin(&store, category, id, &c->hdr);
    for (uint32_t off = 0; st == STORE_OK && off < c->len; off += 1000)
        st = clip_put_write(&store, c->data + off, c->len - off < 1000 ? c->len - off : 1000);
    return st == STORE_OK ? clip_put_commit(&store) : st;
}

/* CRC of a stored clip, or 0 when it is missing or damaged. */
static uint32_t stored_crc(uint8_t category, uint16_t id)
{
    static clip_reader_t r;
    uint32_t crc = 0;
    if (clip_open(&store, &r, category, id) != STORE_OK) return 0;
    if (clip_check(&store, &r) == STORE_OK) crc = r.hdr.crc32;
    clip_close(&store, &r);
    return crc;
}

static void fresh_store(void)
{
    flash_sim_init();
    CHECK(clip_store_format(&store) == STORE_OK);
}

static void put_abc(uint32_t seed, uint32_t c_frames, uint8_t codec)
{
    CHECK(put(CLIP_AREA, 1, make_clip(seed, 100, codec)) == STORE_OK);
    CHECK(put(CLIP_ZONE, 1, make_clip(seed + 1, 100, codec)) == STORE_OK);
    CHECK(put(CLIP_ALARM, 1, make_clip(seed + 2, c_frames, codec)) == STORE_OK);
}

/* SPI time at 20 MHz, with 4 command and address bytes per read. */
static double read_ms(void) { return (flash_sim_stats.reads * 4.0 + flash_sim_stats.read_bytes) * 8 / 20e3; }

/* ---- tests ---- */

static void test_crc(void) { CHECK(crc32_update(0, "123456789", 9) == 0xCBF43926u); }

static void test_never_formats(void)
{
    flash_sim_init();
    memset(flash_sim_mem + CLIP_PART_ADDR, 0x5A, CLIP_PART_SIZE);
    memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
    CHECK(clip_store_mount(&store) == STORE_NO_FS);
    CHECK(put(CLIP_AREA, 1, make_clip(1, 10, CODEC_IMA_ADPCM)) == STORE_NO_FS);
    CHECK(flash_sim_stats.erases == 0 && flash_sim_stats.programs == 0);
    /* The fallback tone plays and playback still ends. */
    uint8_t buf[FRAME_PCM_BYTES];
    int frames = 0, loud = 0;
    player_start(&player, NULL, ids, &one);
    for (player_service(&player); !player_finished(&player); player_service(&player), frames++) {
        player_pull(&player, buf, sizeof buf);
        for (size_t i = 0; i < sizeof buf; i++) if (buf[i]) { loud++; break; }
    }
    player_stop(&player);
    CHECK(frames == 50 + 100 && loud >= 40 && player.underrun_bytes == 0);
}

static void test_bad_uploads(void)
{
    fresh_store();
    put_abc(10, 50, CODEC_IMA_ADPCM);
    const uint32_t old = stored_crc(CLIP_AREA, 1);
    clip_t *c = (clip_t *)make_clip(20, 50, CODEC_IMA_ADPCM);
    CHECK(old != 0);

    c->data[7] ^= 1;                                          /* damaged on the way */
    CHECK(put(CLIP_AREA, 1, c) == STORE_BAD && stored_crc(CLIP_AREA, 1) == old);
    c->data[7] ^= 1;
    c->hdr.version = CLIP_VERSION + 1;
    CHECK(put(CLIP_AREA, 1, c) == STORE_BAD);
    c->hdr.version = CLIP_VERSION;
    c->hdr.codec_id = 9;
    CHECK(put(CLIP_AREA, 1, c) == STORE_BAD);
    c->hdr.codec_id = CODEC_IMA_ADPCM;
    c->hdr.frame_count = 0xFFFFFFFFu;
    CHECK(put(CLIP_AREA, 1, c) == STORE_BAD);
    c->hdr.frame_count = 50;
    CHECK(put(CLIP_CATEGORIES, 1, c) == STORE_BAD);

    CHECK(clip_put_begin(&store, CLIP_AREA, 1, &c->hdr) == STORE_OK);          /* too short */
    CHECK(clip_put_write(&store, c->data, 100) == STORE_OK && clip_put_commit(&store) == STORE_BAD);
    CHECK(clip_put_begin(&store, CLIP_AREA, 1, &c->hdr) == STORE_OK);          /* too long */
    CHECK(clip_put_write(&store, c->data, c->len + 1) == STORE_BAD);
    CHECK(stored_crc(CLIP_AREA, 1) == old);
    CHECK(put(CLIP_AREA, 1, c) == STORE_OK && stored_crc(CLIP_AREA, 1) == c->hdr.crc32);
    CHECK(put(CLIP_AREA, 65535, c) == STORE_OK && stored_crc(CLIP_AREA, 65535) == c->hdr.crc32);
    CHECK(clip_remove(&store, CLIP_AREA, 65535) == STORE_OK && stored_crc(CLIP_AREA, 65535) == 0);
    CHECK(clip_remove(&store, CLIP_AREA, 65535) == STORE_NOT_FOUND);
}

/* littlefs does not notice a flipped bit in audio data. The clip's own CRC must. */
static void test_damaged_clip(void)
{
    fresh_store();
    put_abc(30, 50, CODEC_IMA_ADPCM);
    const clip_t *b = make_clip(31, 100, CODEC_IMA_ADPCM);
    uint8_t *at = NULL;
    for (uint32_t i = 0; i < CLIP_PART_SIZE - 64 && !at; i++)
        if (!memcmp(flash_sim_mem + CLIP_PART_ADDR + i, b->data + 100, 64)) at = flash_sim_mem + CLIP_PART_ADDR + i;
    CHECK(at != NULL);
    *at ^= 1;
    CHECK(clip_store_mount(&store) == STORE_OK && stored_crc(CLIP_ZONE, 1) == 0);
    player_start(&player, &store, ids, &one);
    CHECK(player.missing_clips == 1 && player.clip_count == 2);          /* A and C still play */
    player_stop(&player);
    CHECK(store.open_readers == 0);
}

/* Reference decode with no filesystem or buffers involved. */
static size_t expected_pcm(uint32_t seed, uint8_t codec, uint32_t c_frames, uint8_t repeats, int16_t *out)
{
    const audio_codec_t *cd = audio_codec_get(codec);
    const uint32_t frames[3] = { 100, 100, c_frames };
    size_t n = 50;
    memset(out, 0, 50 * FRAME_PCM_BYTES);
    for (int r = 0; r < repeats; r++)
        for (uint32_t i = 0; i < 3; i++) {
            const uint8_t *in = make_clip(seed + i, frames[i], codec)->data;
            codec_state_t s;
            cd->reset(&s);
            for (uint32_t f = 0; f < frames[i]; f++, in += cd->frame_bytes) cd->decode(&s, in, out + n++ * FRAME_SAMPLES);
            size_t gap = i < 2 ? 10 : r + 1 < repeats ? 75 : 0;
            memset(out + n * FRAME_SAMPLES, 0, gap * FRAME_PCM_BYTES);
            n += gap;
        }
    return n * FRAME_PCM_BYTES;
}

static int16_t want[3000 * FRAME_SAMPLES];
static uint8_t got[sizeof want];

/* Odd-sized USB pulls must not change a single sample. */
static void test_player_output(void)
{
    static const size_t pulls[] = { 2, 62, 64, 512, 640, 1282, 6400 };
    player_config_t cfg = one;
    cfg.repeats = 2;
    for (uint8_t codec = CODEC_PCM16; codec <= CODEC_IMA_ADPCM; codec++) {
        fresh_store();
        put_abc(40, 400, codec);
        size_t len = expected_pcm(40, codec, 400, 2, want);
        for (size_t k = 0; k < sizeof pulls / sizeof *pulls; k++) {
            size_t n = 0;
            player_start(&player, &store, ids, &cfg);
            for (player_service(&player); !player_finished(&player); player_service(&player)) {
                CHECK(n + pulls[k] <= sizeof got);
                player_pull(&player, got + n, pulls[k]);
                n += pulls[k];
            }
            player_stop(&player);
            CHECK(player.underrun_bytes == 0 && n >= len && n - len < pulls[k]);
            CHECK(memcmp(got, want, len) == 0);
        }
    }
}

/* A call that starts during an upload pauses it; the upload then finishes normally. */
static void test_writes_during_playback(void)
{
    uint8_t buf[FRAME_PCM_BYTES];
    fresh_store();
    put_abc(50, 100, CODEC_IMA_ADPCM);
    const size_t len = expected_pcm(50, CODEC_IMA_ADPCM, 100, 1, want);
    const clip_t *c = make_clip(60, 200, CODEC_IMA_ADPCM);
    CHECK(clip_put_begin(&store, CLIP_AREA, 1, &c->hdr) == STORE_OK);
    CHECK(clip_put_write(&store, c->data, 10000) == STORE_OK);

    size_t n = 0;
    player_start(&player, &store, ids, &one);
    CHECK(player.clip_count == 3);
    memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
    for (player_service(&player); !player_finished(&player); player_service(&player)) {
        CHECK(clip_put_write(&store, c->data + 10000, 1000) == STORE_IN_USE);
        CHECK(clip_put_begin(&store, CLIP_ZONE, 1, &c->hdr) == STORE_IN_USE);
        CHECK(clip_put_commit(&store) == STORE_IN_USE);
        CHECK(clip_remove(&store, CLIP_ALARM, 1) == STORE_IN_USE);
        CHECK(clip_store_unmount(&store) == STORE_IN_USE);
        player_pull(&player, buf, sizeof buf);
        memcpy(got + n, buf, sizeof buf);
        n += sizeof buf;
    }
    CHECK(flash_sim_stats.erases == 0 && flash_sim_stats.programs == 0);
    player_stop(&player);
    CHECK(n == len && memcmp(got, want, len) == 0);
    CHECK(clip_put_write(&store, c->data + 10000, c->len - 10000) == STORE_OK);
    CHECK(clip_put_commit(&store) == STORE_OK && stored_crc(CLIP_AREA, 1) == c->hdr.crc32);
}

/* After a failed read the littlefs cache cannot be trusted: stop, never play garbage. */
static void test_read_failure(void)
{
    uint8_t buf[FRAME_PCM_BYTES];
    fresh_store();
    put_abc(70, 100, CODEC_IMA_ADPCM);
    const size_t len = expected_pcm(70, CODEC_IMA_ADPCM, 100, 1, want);
    for (int fail_at = 0; fail_at < 330; fail_at += 3) {
        size_t n = 0;
        player_start(&player, &store, ids, &one);
        for (int t = 0; ; t++) {
            flash_sim_fail_reads(t == fail_at);               /* a single glitch */
            player_service(&player);
            if (player_finished(&player)) break;
            CHECK(n + sizeof buf <= len);
            player_pull(&player, buf, sizeof buf);
            if (player.underrun_bytes) break;
            CHECK(memcmp(buf, (uint8_t *)want + n, sizeof buf) == 0);
            n += sizeof buf;
        }
        flash_sim_fail_reads(false);
        player_stop(&player);
        CHECK(clip_store_mount(&store) == STORE_OK);          /* drops the bad caches */
    }
}

/* Cut the power during every single erase and program while a clip is replaced. */
static long cut_everywhere(uint8_t category, const clip_t *c, uint32_t old)
{
    static uint8_t *before;
    if (!before) before = malloc(CLIP_PART_SIZE);
    if (!before) abort();
    memcpy(before, flash_sim_mem + CLIP_PART_ADDR, CLIP_PART_SIZE);
    for (long n = 0;; n++) {
        memcpy(flash_sim_mem + CLIP_PART_ADDR, before, CLIP_PART_SIZE);
        CHECK(clip_store_mount(&store) == STORE_OK);
        flash_sim_cut_power_after(n);
        const store_status_t st = put(category, 1, c);
        const bool cut = flash_sim_is_dead();
        flash_sim_power_on();
        CHECK(clip_store_mount(&store) == STORE_OK);
        const uint32_t now = stored_crc(category, 1);
        CHECK(now == old || now == c->hdr.crc32);
        for (uint8_t k = 0; k < CLIP_CATEGORIES; k++) CHECK(stored_crc(k, 1) != 0);
        if (!cut) { CHECK(st == STORE_OK && now == c->hdr.crc32); free(before); before = NULL; return n; }
        if (st == STORE_OK) CHECK(now == c->hdr.crc32);
        /* The interrupted upload can simply be repeated. */
        if (n % 8 == 0) CHECK(put(category, 1, c) == STORE_OK && stored_crc(category, 1) == c->hdr.crc32);
    }
}

static void test_power_cuts(void)
{
    fresh_store();
    put_abc(80, 300, CODEC_IMA_ADPCM);
    const long n = cut_everywhere(CLIP_ALARM, make_clip(90, 600, CODEC_IMA_ADPCM), stored_crc(CLIP_ALARM, 1));
    printf("  power cut at each of %ld flash operations: always the old or the new clip\n", n);
}

/* Thousands of random changes with random power cuts, checked against a model. */
static void test_random_cuts(void)
{
    enum { N = 12, ROUNDS = 3000 };
    uint32_t model[3][N] = { { 0 } };
    long cuts = 0;
    fresh_store();
    srand(1);
    for (uint32_t k = 0; k < ROUNDS; k++) {
        const uint32_t c = (uint32_t)rand() % 3, id = (uint32_t)rand() % N;
        const uint8_t cat = (uint8_t)c;
        const bool del = rand() % 4 == 0;
        uint32_t next = 0;
        if (rand() % 2) flash_sim_cut_power_after(rand() % 120);
        if (del) {
            (void)clip_remove(&store, cat, (uint16_t)id);
        } else {
            const clip_t *clip = make_clip(1000 + k, 1u + (uint32_t)rand() % 200u, CODEC_IMA_ADPCM);
            next = clip->hdr.crc32;
            (void)put(cat, (uint16_t)id, clip);
        }
        const bool cut = flash_sim_is_dead();
        flash_sim_power_on();
        if (cut) { cuts++; CHECK(clip_store_mount(&store) == STORE_OK); }
        const uint32_t now = stored_crc(cat, (uint16_t)id);
        CHECK(cut ? now == next || now == model[c][id] : now == next);
        model[c][id] = now;
        if (k % 50 == 0)
            for (uint32_t i = 0; i < 3 * N; i++)
                CHECK(stored_crc((uint8_t)(i / N), (uint16_t)(i % N)) == model[i / N][i % N]);
    }
    printf("  %d random changes with %ld power cuts: no clip lost or mixed up\n", ROUNDS, cuts);
}

/* Make the flash busy for a while, at every possible moment of a message. */
static uint32_t stall(int start, int frames)
{
    uint8_t buf[FRAME_PCM_BYTES];
    player_start(&player, &store, ids, &one);
    player_service(&player);
    for (int t = 0; !player_finished(&player); t++) {
        flash_sim_set_busy(t >= start && t < start + frames);
        player_service(&player);
        player_pull(&player, buf, sizeof buf);
    }
    flash_sim_set_busy(false);
    player_stop(&player);
    CHECK(!player.read_failed);
    return player.underrun_bytes;
}

static void test_flash_stalls(void)
{
    const int total = 50 + 100 + 10 + 100 + 10 + 150;
    int longest = 0;
    fresh_store();
    put_abc(100, 150, CODEC_IMA_ADPCM);
    for (int frames = 20; frames < 100; frames++) {           /* 400 ms upwards */
        uint32_t worst = 0;
        for (int start = 0; start < total; start++) {
            uint32_t u = stall(start, frames);
            if (u > worst) worst = u;
        }
        if (worst) break;
        longest = frames;
    }
    CHECK(longest * 20 >= 400);                               /* a worst-case 4 kB sector erase */
    CHECK(stall(280, 100) > 0 && stall(280, 100) % 2 == 0);   /* whole samples lost, never half */
    printf("  longest flash stall without a dropout: %d ms\n", longest * 20);
}

static void report_call(const char *label)
{
    uint8_t buf[FRAME_PCM_BYTES];
    memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
    player_start(&player, &store, ids, &one);
    player_service(&player);
    CHECK(player.clip_count == 3);
    const flash_sim_stats_t open = flash_sim_stats;
    const double open_ms = read_ms();
    uint32_t worst = 0;
    while (!player_finished(&player)) {
        memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
        player_pull(&player, buf, sizeof buf);
        player_service(&player);
        if (flash_sim_stats.reads > worst) worst = flash_sim_stats.reads;
    }
    player_stop(&player);
    printf("  %s: preparing a call takes %u reads, %u kB, about %.0f ms; at most %u reads per 20 ms while playing\n",
           label, open.reads, open.read_bytes / 1000, open_ms, worst);
}

/* Typical clips (2 s, 2 s, 15 s) until nothing fits, then work in what little space is left. */
static void test_full_partition(void)
{
    uint32_t used, n = 0;
    store_status_t st = STORE_OK;
    double slowest = 0;
    fresh_store();
    while (st == STORE_OK) {
        n++;
        for (uint32_t c = 0; c < 3 && st == STORE_OK; c++) {
            const clip_t *clip = make_clip(5000 + 3 * n + c, c < 2 ? 100 : 750, CODEC_IMA_ADPCM);
            st = clip_put_begin(&store, (uint8_t)c, (uint16_t)n, &clip->hdr);
            for (uint32_t off = 0; st == STORE_OK && off < clip->len; off += 1000) {
                memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
                st = clip_put_write(&store, clip->data + off, clip->len - off < 1000 ? clip->len - off : 1000);
                if (read_ms() > slowest) slowest = read_ms();
            }
            if (st == STORE_OK) st = clip_put_commit(&store);
        }
        if (n == 1) report_call("3 clips stored");
        if (n == 90) {                                        /* littlefs has to find free space again after a restart */
            CHECK(clip_store_mount(&store) == STORE_OK);
            memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
            const clip_t *clip = make_clip(1, 2, CODEC_IMA_ADPCM);
            CHECK(put(CLIP_AREA, 999, clip) == STORE_OK);
            printf("  first upload after a restart at 90 clips per category: %.0f ms of flash reads\n", read_ms());
            CHECK(clip_remove(&store, CLIP_AREA, 999) == STORE_OK);
        }
    }
    CHECK(st == STORE_FULL);
    n--;
    CHECK(clip_store_used_blocks(&store, &used) == STORE_OK);
    printf("  full at %u clips per category, %u of %u blocks used\n", n, used, BLOCKS);
    report_call("full partition");
    printf("  slowest 1 kB upload step until full: %.0f ms (erases not included)\n", slowest);

    /* Full: a long replacement is refused and nothing is lost. */
    CHECK(clip_store_mount(&store) == STORE_OK);
    const uint32_t old = stored_crc(CLIP_ALARM, 1);
    CHECK(put(CLIP_ALARM, 1, make_clip(9000, 750, CODEC_IMA_ADPCM)) == STORE_FULL && stored_crc(CLIP_ALARM, 1) == old);
    for (uint32_t i = 1; i <= n; i++)
        for (uint32_t c = 0; c < 3; c++)
            CHECK(stored_crc((uint8_t)c, (uint16_t)i) ==
                  make_clip(5000 + 3 * i + c, c < 2 ? 100 : 750, CODEC_IMA_ADPCM)->hdr.crc32);

    /* Room for one long clip is enough to replace any clip, over and over, also with power cuts. */
    CHECK(clip_remove(&store, CLIP_ALARM, (uint16_t)n) == STORE_OK);
    for (uint32_t i = 0; i < 200; i++) {
        const clip_t *clip = make_clip(9100 + i, 750, CODEC_IMA_ADPCM);
        CHECK(put(CLIP_ALARM, 1, clip) == STORE_OK && stored_crc(CLIP_ALARM, 1) == clip->hdr.crc32);
    }
    const long cuts = cut_everywhere(CLIP_AREA, make_clip(9900, 100, CODEC_IMA_ADPCM), stored_crc(CLIP_AREA, 1));
    printf("  nearly full: 200 replacements in a row, then a power cut at each of %ld operations\n", cuts);
}

/* ---- the manifest ---- */

static manifest_reader_t mf;
static clip_reader_t reader;

static manifest_entry_t entry_for(uint8_t category, uint16_t id, const clip_t *c)
{
    return (manifest_entry_t){ category, 0, id, c->len + (uint32_t)sizeof(clip_header_t), c->hdr.crc32 };
}

static store_status_t put_manifest(const manifest_entry_t *e, uint16_t count)
{
    manifest_header_t h = { MANIFEST_MAGIC, MANIFEST_VERSION, 0, count, 0 };
    h.crc32 = crc32_update(crc32_update(0, &h, offsetof(manifest_header_t, crc32)), e, count * sizeof *e);
    store_status_t st = manifest_put_begin(&store, &h);
    if (st == STORE_OK && count) st = clip_put_write(&store, e, count * (uint32_t)sizeof *e);
    return st == STORE_OK ? clip_put_commit(&store) : st;
}

static uint32_t stored_set(void)
{
    const uint32_t id = manifest_open(&store, &mf) == STORE_OK ? mf.hdr.crc32 : 0;
    manifest_close(&store, &mf);
    return id;
}

/* Differences between the stored clips and the stored manifest, from headers only. */
static uint32_t differences(void)
{
    static clip_walk_t w;
    manifest_entry_t e;
    uint32_t n = 0;
    uint16_t id;
    CHECK(manifest_open(&store, &mf) == STORE_OK);
    for (uint16_t i = 0; i < mf.hdr.count; i++) {
        CHECK(manifest_entry(&store, &mf, i, &e) == STORE_OK);
        n += clip_state(&store, &reader, &e) != CLIP_CURRENT;
    }
    memset(&w, 0, sizeof w);
    while (clip_walk(&store, &w, &id) == STORE_OK) n += manifest_find(&store, &mf, w.category, id, &e) == STORE_NOT_FOUND;
    manifest_close(&store, &mf);
    return n;
}

static void test_manifest(void)
{
    manifest_entry_t e[6];
    fresh_store();
    CHECK(manifest_open(&store, &mf) == STORE_NOT_FOUND);
    for (uint16_t i = 0; i < 6; i++) {
        const clip_t *c = make_clip(200u + i, 20, CODEC_IMA_ADPCM);
        e[i] = entry_for((uint8_t)(i / 2), (uint16_t)(i % 2 * 300 + 1), c);
        CHECK(put(e[i].category, e[i].id, c) == STORE_OK);
    }
    CHECK(put_manifest(e, 6) == STORE_OK && differences() == 0);
    const uint32_t good = stored_set();
    CHECK(good != 0);

    /* Whatever is wrong with a new manifest, the old one stays. */
    manifest_entry_t t = e[1];
    e[1] = e[2]; e[2] = t;
    CHECK(put_manifest(e, 6) == STORE_BAD && stored_set() == good);         /* out of order */
    e[2] = e[1];
    CHECK(put_manifest(e, 6) == STORE_BAD && stored_set() == good);         /* listed twice */
    e[1] = t; e[2] = entry_for(1, 1, make_clip(202, 20, CODEC_IMA_ADPCM));
    e[5].category = 3;
    CHECK(put_manifest(e, 6) == STORE_BAD && stored_set() == good);
    e[5].category = 2;
    e[4].size = e[5].size = 5u << 20;                                       /* 5 + 5 MB fit, but not while replacing one */
    CHECK(put_manifest(e, 6) == STORE_FULL && stored_set() == good);
    manifest_header_t h = { MANIFEST_MAGIC, MANIFEST_VERSION, 0, 1, 0x12345678 };
    CHECK(manifest_put_begin(&store, &h) == STORE_OK && clip_put_write(&store, e, sizeof *e) == STORE_OK);
    CHECK(clip_put_commit(&store) == STORE_BAD && stored_set() == good);    /* damaged on the way */
    h.version++;
    CHECK(manifest_put_begin(&store, &h) == STORE_BAD);

    /* An open manifest cannot be replaced, but clips can. */
    CHECK(manifest_open(&store, &mf) == STORE_OK);
    CHECK(put_manifest(e, 3) == STORE_IN_USE);
    manifest_close(&store, &mf);
    CHECK(clip_put_commit(&store) == STORE_OK && stored_set() != good);     /* it waited */

    /* Every kind of difference. */
    const clip_t *c = make_clip(200, 20, CODEC_IMA_ADPCM);
    e[4] = entry_for(2, 1, make_clip(204, 20, CODEC_IMA_ADPCM)); e[5] = entry_for(2, 301, make_clip(205, 20, CODEC_IMA_ADPCM));
    CHECK(put_manifest(e, 6) == STORE_OK && stored_set() == good && differences() == 0);
    CHECK(put(0, 1, make_clip(1, 20, CODEC_IMA_ADPCM)) == STORE_OK && clip_state(&store, &reader, &e[0]) == CLIP_OTHER_VERSION);
    CHECK(clip_remove(&store, 0, 1) == STORE_OK && clip_state(&store, &reader, &e[0]) == CLIP_MISSING);
    c = make_clip(200, 20, CODEC_IMA_ADPCM);
    CHECK(put(1, 7, c) == STORE_OK && differences() == 2);                  /* one missing, one extra */
    CHECK(put(0, 1, c) == STORE_OK && clip_remove(&store, 1, 7) == STORE_OK && differences() == 0);
    CHECK(put_manifest(NULL, 0) == STORE_OK && differences() == 6);         /* an empty set is valid */
}

/* An update from one set of clips to another: one changed, one new, one removed, two unchanged. */
enum { SET = 4 };
static const struct { uint8_t category; uint16_t id; uint32_t seed; } set_a[SET] = { { 0, 1, 300 }, { 1, 1, 301 }, { 2, 1, 302 }, { 2, 2, 303 } },
                                                                      set_b[SET] = { { 0, 1, 300 }, { 1, 1, 310 }, { 2, 1, 302 }, { 2, 3, 311 } };

static store_status_t update_to(const void *set, int *sent)
{
    static clip_walk_t w;
    const struct { uint8_t category; uint16_t id; uint32_t seed; } *want = set;
    manifest_entry_t e[SET], found;
    uint16_t id;
    *sent = 0;
    for (int i = 0; i < SET; i++) e[i] = entry_for(want[i].category, want[i].id, make_clip(want[i].seed, 40, CODEC_IMA_ADPCM));
    store_status_t st = put_manifest(e, SET);
    if (st == STORE_OK) st = manifest_open(&store, &mf);
    memset(&w, 0, sizeof w);
    while (st == STORE_OK && (st = clip_walk(&store, &w, &id)) == STORE_OK)
        if (manifest_find(&store, &mf, w.category, id, &found) == STORE_NOT_FOUND) st = clip_remove(&store, w.category, id);
    clip_walk_end(&store, &w);
    if (st == STORE_NOT_FOUND) st = STORE_OK;
    for (int i = 0; i < SET && st == STORE_OK; i++)
        if (clip_state(&store, &reader, &e[i]) != CLIP_CURRENT) {
            st = put(e[i].category, e[i].id, make_clip(want[i].seed, 40, CODEC_IMA_ADPCM));
            *sent += 1;
        }
    manifest_close(&store, &mf);
    return st;
}

static void test_update_power_cuts(void)
{
    int sent;
    long n = 0, unfinished = 0;
    fresh_store();
    CHECK(update_to(set_a, &sent) == STORE_OK && sent == SET && differences() == 0);
    const uint32_t old = stored_set();
    uint8_t *before = malloc(CLIP_PART_SIZE);
    if (!before) abort();
    memcpy(before, flash_sim_mem + CLIP_PART_ADDR, CLIP_PART_SIZE);
    for (;; n++) {
        memcpy(flash_sim_mem + CLIP_PART_ADDR, before, CLIP_PART_SIZE);
        memset(&mf, 0, sizeof mf);
        CHECK(clip_store_mount(&store) == STORE_OK);
        flash_sim_cut_power_after(n);
        const store_status_t st = update_to(set_b, &sent);
        const bool cut = flash_sim_is_dead();
        flash_sim_power_on();
        if (!cut) { CHECK(st == STORE_OK && sent == 2 && differences() == 0); break; }
        memset(&mf, 0, sizeof mf);
        memset(&reader, 0, sizeof reader);
        CHECK(clip_store_mount(&store) == STORE_OK);
        /* Either nothing has happened, or the device knows how much is left to do. */
        const uint32_t set = stored_set(), left = differences();
        CHECK(set != 0 && (set == old ? left == 0 : left <= 3));
        unfinished += left > 0;
        CHECK(stored_crc(0, 1) && stored_crc(1, 1) && stored_crc(2, 1));    /* every clip that stays is intact */
        CHECK(update_to(set_b, &sent) == STORE_OK && sent <= 2 && differences() == 0 && stored_crc(2, 3) && !stored_crc(2, 2));
    }
    free(before);
    printf("  power cut at each of %ld flash operations of an update: resumed every time, %ld times noticed as unfinished\n", n, unfinished);
    CHECK(unfinished > 20);
}

static void manifest_cost(uint16_t each)
{
    static manifest_entry_t e[270];
    uint8_t buf[512];
    const uint16_t total = (uint16_t)(3 * each);
    fresh_store();
    for (uint16_t i = 0; i < total; i++) {
        const uint8_t c = (uint8_t)(i / each);
        const clip_t *clip = make_clip(20000u + i, c < 2 ? 100 : 750, CODEC_IMA_ADPCM);
        e[i] = entry_for(c, (uint16_t)(i % each + 1), clip);
        CHECK(put(c, e[i].id, clip) == STORE_OK);
    }
    CHECK(put_manifest(e, total) == STORE_OK);
    CHECK(clip_store_mount(&store) == STORE_OK);
    memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
    CHECK(stored_set() != 0);
    const double id_ms = read_ms();
    memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
    CHECK(manifest_open(&store, &mf) == STORE_OK);
    for (uint8_t c = 0; c < 3; c++) CHECK(manifest_find(&store, &mf, c, each, e) == STORE_OK);
    manifest_close(&store, &mf);
    const double call_ms = read_ms();
    memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
    CHECK(differences() == 0);
    const double quick_ms = read_ms();
    memset(&flash_sim_stats, 0, sizeof flash_sim_stats);
    CHECK(manifest_open(&store, &mf) == STORE_OK);
    for (uint16_t i = 0; i < total; i++) {
        CHECK(manifest_entry(&store, &mf, i, e) == STORE_OK && clip_open(&store, &reader, e->category, e->id) == STORE_OK);
        for (uint32_t left = reader.audio_bytes; left; left -= left < sizeof buf ? left : (uint32_t)sizeof buf)
            CHECK(clip_read(&store, &reader, buf, left < sizeof buf ? left : (uint32_t)sizeof buf) == STORE_OK);
        clip_close(&store, &reader);
    }
    manifest_close(&store, &mf);
    printf("  %u clips, flash time: which set %.1f ms, is a call's clips current %.1f ms, quick check %.0f ms, all audio %.0f ms\n",
           total, id_ms, call_ms, quick_ms, read_ms());
}

static void test_manifest_cost(void) { manifest_cost(50); manifest_cost(90); }

int main(void)
{
    static const struct { const char *name; void (*fn)(void); } tests[] = {
        { "crc32", test_crc }, { "a failed mount never formats; fallback tone", test_never_formats },
        { "bad uploads are rejected", test_bad_uploads }, { "damaged clip is detected and skipped", test_damaged_clip },
        { "player output is bit-exact", test_player_output },
        { "no writes during playback; upload resumes", test_writes_during_playback },
        { "read failure never plays garbage", test_read_failure }, { "power cuts", test_power_cuts },
        { "random changes and power cuts", test_random_cuts }, { "flash stalls", test_flash_stalls },
        { "full partition", test_full_partition },
        { "manifest: validation and differences", test_manifest },
        { "manifest: power cuts during an update", test_update_power_cuts }, { "manifest: cost", test_manifest_cost } };
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        tests[i].fn();
        printf("ok %s\n", tests[i].name);
    }
    printf("%d checks passed\n", checks);
    printf("RAM on this 64-bit PC: player %zu bytes, clip store %zu bytes, manifest reader %zu bytes\n",
           sizeof(player_t), sizeof(clip_store_t), sizeof(manifest_reader_t));
    free(flash_sim_mem);
    return 0;
}
