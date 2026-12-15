/* Core tests: library validation, power cuts, flash stalls, decoder, player timing. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "crc32.h"
#include "flash_sim.h"
#include "player.h"

static int checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static const uint16_t ids[3] = { 1, 1, 1 };
static const player_config_t one = { .lead_in_ms = 1000, .repeat_gap_ms = 1500, .repeats = 1 };
static uint8_t image[2u << 20];

/* Three clips (A 2 s, B 2 s, C c_frames) of pseudo-random data; the seed makes versions differ. */
static uint32_t make_image(unsigned seed, uint16_t c_frames, uint8_t codec)
{
    const uint16_t frames[3] = { 100, 100, c_frames };
    const uint32_t fb = audio_codec_get(codec)->frame_bytes;
    audio_lib_header_t h = { AUDIO_LIB_MAGIC, AUDIO_LIB_VERSION, codec, 0, 0, 3, 0, 0, 0 };
    audio_entry_t e[3];
    uint8_t *audio = image + sizeof h + sizeof e;
    uint32_t off = 0;
    srand(seed);
    for (int i = 0; i < 3; i++) {
        uint32_t len = frames[i] * fb;
        for (uint32_t k = 0; k < len; k++) audio[off + k] = (uint8_t)(rand() >> 7);
        e[i] = (audio_entry_t){ (uint8_t)('A' + i), 0, 1, off, frames[i], 200, crc32_update(0, audio + off, len) };
        off += len;
    }
    memcpy(image + sizeof h, e, sizeof e);
    h.total_length = (uint32_t)(sizeof h + sizeof e) + off;
    h.payload_crc32 = crc32_update(0, image + sizeof h, h.total_length - sizeof h);
    h.header_crc32 = audio_lib_header_crc(&h);
    memcpy(image, &h, sizeof h);
    return h.total_length;
}

static lib_status_t install(uint32_t len)
{
    audio_lib_update_t u;
    audio_lib_header_t h;
    memcpy(&h, image, sizeof h);
    lib_status_t st = audio_lib_update_begin(&u, &h);
    for (uint32_t off = sizeof h; st == LIB_OK && off < len; off += 1000)
        st = audio_lib_update_write(&u, image + off, len - off < 1000 ? len - off : 1000);
    return st == LIB_OK ? audio_lib_update_commit(&u) : st;
}

static bool all_clips_good(const audio_lib_t *lib)
{
    audio_entry_t e;
    for (uint8_t c = 'A'; c <= 'C'; c++)
        if (audio_lib_find(lib, c, 1, &e) != LIB_OK || audio_lib_check_clip(lib, &e) != LIB_OK) return false;
    return true;
}

static void test_crc(void) { CHECK(crc32_update(0, "123456789", 9) == 0xCBF43926u); }

static void test_header_corruption(void)
{
    audio_lib_t lib;
    flash_sim_init();
    CHECK(audio_lib_open(&lib) == LIB_NONE);
    uint32_t len = make_image(1, 100, CODEC_IMA_ADPCM);
    CHECK(install(len) == LIB_OK);
    CHECK(audio_lib_open(&lib) == LIB_OK && all_clips_good(&lib));
    for (size_t bit = 0; bit < sizeof(audio_lib_header_t) * 8; bit++) {
        flash_sim_mem[AUDIO_SLOT0_ADDR + bit / 8] ^= (uint8_t)(1u << bit % 8);
        CHECK(audio_lib_open(&lib) == LIB_NONE);
        flash_sim_mem[AUDIO_SLOT0_ADDR + bit / 8] ^= (uint8_t)(1u << bit % 8);
    }
    /* Correct CRC, but a format or codec this firmware does not know (rollback case). */
    audio_lib_header_t h, good;
    memcpy(&good, flash_sim_mem + AUDIO_SLOT0_ADDR, sizeof good);
    for (int k = 0; k < 4; k++) {
        h = good;
        if (k == 0) h.format_version = 2;
        if (k == 1) h.codec_id = 9;
        if (k == 2) h.total_length = AUDIO_SLOT_SIZE + 1;
        if (k == 3) h.entry_count = 0x10000000u;
        h.header_crc32 = audio_lib_header_crc(&h);
        memcpy(flash_sim_mem + AUDIO_SLOT0_ADDR, &h, sizeof h);
        CHECK(audio_lib_open(&lib) == LIB_NONE);
    }
}

static void test_bad_clips(void)
{
    static player_t p;
    audio_lib_t lib;
    audio_entry_t e;
    flash_sim_init();
    CHECK(install(make_image(2, 100, CODEC_IMA_ADPCM)) == LIB_OK && audio_lib_open(&lib) == LIB_OK);
    CHECK(audio_lib_find(&lib, 'B', 7, &e) == LIB_NOT_FOUND);
    CHECK(audio_lib_find(&lib, 'B', 1, &e) == LIB_OK);
    flash_sim_mem[lib.audio_addr + e.offset + 5000] ^= 1;
    player_start(&p, &lib, ids, &one);
    CHECK(p.missing_clips == 1 && p.clip_count == 2);          /* damaged B skipped, A and C kept */
    /* An entry pointing outside the library must never be read. */
    uint32_t entry_b = lib.slot_addr + (uint32_t)(sizeof(audio_lib_header_t) + sizeof e);
    e.offset = 0xFFFFFF00u;
    memcpy(flash_sim_mem + entry_b, &e, sizeof e);
    CHECK(audio_lib_find(&lib, 'B', 1, &e) == LIB_BAD);
    /* No library at all: the fallback tone plays and playback still ends. */
    uint8_t buf[FRAME_PCM_BYTES];
    int frames = 0, loud = 0;
    player_start(&p, NULL, ids, &one);
    for (player_service(&p); !player_finished(&p); player_service(&p), frames++) {
        player_pull(&p, buf, sizeof buf);
        for (size_t i = 0; i < sizeof buf; i++) if (buf[i]) { loud++; break; }
    }
    CHECK(frames == 50 + 100 && loud >= 40 && p.underrun_bytes == 0);
}

/* Cut the power during every single erase and program of an update. */
static void test_power_cuts(void)
{
    audio_lib_t lib;
    uint32_t new_len;
    long cuts = 0;
    flash_sim_init();
    CHECK(install(make_image(3, 300, CODEC_IMA_ADPCM)) == LIB_OK);                 /* slot 0, sequence 1 */
    CHECK(install(make_image(4, 300, CODEC_IMA_ADPCM)) == LIB_OK);                 /* slot 1, sequence 2 */
    new_len = make_image(5, 600, CODEC_IMA_ADPCM);
    uint8_t *before = malloc(new_len + FLASH_BLOCK_SIZE);
    if (!before) abort();
    memcpy(before, flash_sim_mem + AUDIO_SLOT0_ADDR, new_len + FLASH_BLOCK_SIZE);
    for (long n = 0;; n++) {
        memcpy(flash_sim_mem + AUDIO_SLOT0_ADDR, before, new_len + FLASH_BLOCK_SIZE);
        flash_sim_cut_power_after(n);
        lib_status_t st = install(new_len);
        bool cut = flash_sim_is_dead();
        flash_sim_power_on();
        CHECK(audio_lib_open(&lib) == LIB_OK && all_clips_good(&lib));
        if (!cut) {
            CHECK(st == LIB_OK && lib.hdr.sequence == 3 && lib.slot_addr == AUDIO_SLOT0_ADDR);
            break;
        }
        CHECK(st != LIB_OK);
        CHECK(lib.hdr.sequence == 2 && lib.slot_addr == AUDIO_SLOT1_ADDR);         /* old one still plays */
        cuts++;
    }
    free(before);
    printf("  power cut at each of %ld flash operations: the old library always survived\n", cuts);
}

static void test_sequence_wrap(void)
{
    audio_lib_t lib;
    flash_sim_init();
    CHECK(install(make_image(6, 10, CODEC_IMA_ADPCM)) == LIB_OK);
    audio_lib_header_t h;
    memcpy(&h, flash_sim_mem + AUDIO_SLOT0_ADDR, sizeof h);
    h.sequence = 0xFFFFFFFFu;
    h.header_crc32 = audio_lib_header_crc(&h);
    memcpy(flash_sim_mem + AUDIO_SLOT0_ADDR, &h, sizeof h);
    CHECK(install(make_image(7, 10, CODEC_IMA_ADPCM)) == LIB_OK);
    CHECK(audio_lib_open(&lib) == LIB_OK && lib.hdr.sequence == 0 && lib.slot_addr == AUDIO_SLOT1_ADDR);
}

/* Reference decode straight from the image, with no buffers involved. */
static size_t expected_pcm(uint8_t codec, uint16_t c_frames, uint8_t repeats, int16_t *out)
{
    const audio_codec_t *c = audio_codec_get(codec);
    const uint16_t frames[3] = { 100, 100, c_frames };
    size_t n = 50;
    memset(out, 0, 50 * FRAME_PCM_BYTES);
    for (int r = 0; r < repeats; r++) {
        const uint8_t *in = image + sizeof(audio_lib_header_t) + 3 * sizeof(audio_entry_t);
        for (int i = 0; i < 3; i++) {
            codec_state_t s;
            c->reset(&s);
            for (int f = 0; f < frames[i]; f++, in += c->frame_bytes) c->decode(&s, in, out + n++ * FRAME_SAMPLES);
            size_t gap = i < 2 ? 10 : r + 1 < repeats ? 75 : 0;
            memset(out + n * FRAME_SAMPLES, 0, gap * FRAME_PCM_BYTES);
            n += gap;
        }
    }
    return n * FRAME_PCM_BYTES;
}

/* Odd-sized USB pulls must not change a single sample. */
static void test_player_output(void)
{
    static player_t p;
    static int16_t want[3000 * FRAME_SAMPLES];
    static uint8_t got[sizeof want];
    static const size_t pulls[] = { 2, 62, 64, 512, 640, 1282, 6400 };
    audio_lib_t lib;
    player_config_t cfg = one;
    cfg.repeats = 2;
    for (uint8_t codec = CODEC_PCM16; codec <= CODEC_IMA_ADPCM; codec++) {
        flash_sim_init();
        CHECK(install(make_image(8, 400, codec)) == LIB_OK && audio_lib_open(&lib) == LIB_OK);
        size_t len = expected_pcm(codec, 400, 2, want);
        for (size_t k = 0; k < sizeof pulls / sizeof *pulls; k++) {
            size_t n = 0;
            player_start(&p, &lib, ids, &cfg);
            for (player_service(&p); !player_finished(&p); player_service(&p)) {
                CHECK(n + pulls[k] <= sizeof got);
                player_pull(&p, got + n, pulls[k]);
                n += pulls[k];
            }
            CHECK(p.underrun_bytes == 0 && n >= len && n - len < pulls[k]);
            CHECK(memcmp(got, want, len) == 0);
        }
    }
}

/* Make the flash unreadable for a while, at every possible moment of a message. */
static uint32_t stall(const audio_lib_t *lib, int start, int frames)
{
    static player_t p;
    uint8_t buf[FRAME_PCM_BYTES];
    player_start(&p, lib, ids, &one);
    player_service(&p);
    for (int t = 0; !player_finished(&p); t++) {
        flash_sim_set_busy(t >= start && t < start + frames);
        player_service(&p);
        player_pull(&p, buf, sizeof buf);
    }
    flash_sim_set_busy(false);
    return p.underrun_bytes;
}

static void test_flash_stalls(void)
{
    audio_lib_t lib;
    flash_sim_init();
    CHECK(install(make_image(9, 150, CODEC_IMA_ADPCM)) == LIB_OK && audio_lib_open(&lib) == LIB_OK);
    const int total = 50 + 100 + 10 + 100 + 10 + 150;
    int longest = 0;
    for (int frames = 20; frames < 100; frames++)       /* 400 ms upwards */ {
        uint32_t worst = 0;
        for (int start = 0; start < total; start++) {
            uint32_t u = stall(&lib, start, frames);
            if (u > worst) worst = u;
        }
        if (worst) break;
        longest = frames;
    }
    CHECK(longest * 20 >= 400);                   /* survives a worst-case 4 kB sector erase */
    CHECK(stall(&lib, 280, 100) > 0);             /* a worst-case 64 kB erase (2 s) does not fit */
    CHECK(stall(&lib, 280, 100) % 2 == 0);        /* whole samples lost, never half */
    printf("  longest flash stall without a dropout: %d ms\n", longest * 20);
}

int main(void)
{
    static const struct { const char *name; void (*fn)(void); } tests[] = {
        { "crc32", test_crc }, { "header corruption and unknown versions", test_header_corruption },
        { "missing, damaged and out-of-range clips", test_bad_clips }, { "power cuts", test_power_cuts },
        { "sequence wrap", test_sequence_wrap }, { "player output is bit-exact", test_player_output },
        { "flash stalls", test_flash_stalls } };
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        tests[i].fn();
        printf("ok %s\n", tests[i].name);
    }
    printf("%d checks passed; buffers and player state: %zu bytes\n", checks, sizeof(player_t));
    free(flash_sim_mem);
    return 0;
}
