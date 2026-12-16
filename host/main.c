/* gsm_poc image  FLASH.img CLIPS.lfs                       program a littlefs image, as in production
 * gsm_poc sync   FLASH.img DIR                             update to the clips in DIR, sending only what differs
 * gsm_poc list   FLASH.img                                 show the clips on the device
 * gsm_poc play   FLASH.img AREA ZONE ALARM OUT.wav                   render the message to a file */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "clip_set.h"
#include "flash_sim.h"
#include "player.h"

static const player_config_t config = { .lead_in_ms = 1000, .repeat_gap_ms = 1500, .repeats = 2 };
static player_t player;
static clip_store_t store;

static int die(const char *what) { fprintf(stderr, "error: %s\n", what); return 1; }

/* Programs only the sectors the image covers. littlefs erases the rest before it uses it. */
static int cmd_image(const char *img, const char *path)
{
    uint8_t sector[FLASH_SECTOR_SIZE];
    uint32_t off = 0;
    size_t n;
    if (flash_sim_load(img)) return die("flash image is not 64 MB");
    FILE *f = fopen(path, "rb");
    if (!f) return die("cannot read the littlefs image");
    while ((n = fread(sector, 1, sizeof sector, f)) > 0) {
        if (off >= CLIP_PART_SIZE) return die("image is larger than the partition");
        if (flash_erase_sector(CLIP_PART_ADDR + off) != FLASH_OK) return die("erase failed");
        for (size_t i = 0; i < n; i += FLASH_PAGE_SIZE)
            if (flash_program(CLIP_PART_ADDR + off + (uint32_t)i, sector + i,
                              n - i < FLASH_PAGE_SIZE ? n - i : FLASH_PAGE_SIZE) != FLASH_OK)
                return die("program failed");
        off += FLASH_SECTOR_SIZE;
    }
    fclose(f);
    if (clip_store_mount(&store) != STORE_OK) return die("the image does not mount");
    if (flash_sim_save(img)) return die("cannot save the flash image");
    printf("littlefs image programmed: %u sectors\n", off / FLASH_SECTOR_SIZE);
    return 0;
}

static bool on_device(uint8_t category, uint16_t id, clip_header_t *h)
{
    static clip_reader_t r;
    if (clip_open(&store, &r, category, id) != STORE_OK) return false;
    *h = r.hdr;
    const bool good = clip_check(&store, &r) == STORE_OK;
    clip_close(&store, &r);
    return good;
}

static store_status_t send_file(FILE *f)
{
    uint8_t buf[512];
    store_status_t st = STORE_OK;
    for (size_t n; st == STORE_OK && (n = fread(buf, 1, sizeof buf, f)) > 0; )
        st = clip_put_write(&store, buf, (uint32_t)n);
    if (st == STORE_OK) st = clip_put_commit(&store);
    clip_put_abort(&store);
    return st;
}

/* What the configuration app would do over its link: the manifest first, then what the device lacks. */
static int cmd_sync(const char *img, const char *dir)
{
    static manifest_reader_t m;
    static clip_walk_t walk;
    char path[1024];
    manifest_header_t mh;
    manifest_entry_t e;
    clip_header_t h;
    uint16_t id;
    int sent = 0, same = 0, removed = 0;
    if (flash_sim_load(img)) return die("flash image is not 64 MB");
    if (clip_store_mount(&store) != STORE_OK) return die("partition does not mount; program an image first");

    snprintf(path, sizeof path, "%s/%s", dir, MANIFEST_PATH);
    FILE *f = fopen(path, "rb");
    if (!f || fread(&mh, sizeof mh, 1, f) != 1) return die("no manifest; make the folder with tools/pack.py");
    if (manifest_open(&store, &m) != STORE_OK || m.hdr.crc32 != mh.crc32) {
        manifest_close(&store, &m);
        store_status_t st = manifest_put_begin(&store, &mh);
        if (st == STORE_OK) st = send_file(f);
        if (st != STORE_OK) return die(st == STORE_FULL ? "the set does not fit" : "manifest rejected");
        if (manifest_open(&store, &m) != STORE_OK) return die("cannot read the manifest back");
    }
    fclose(f);
    while (clip_walk(&store, &walk, &id) == STORE_OK)
        if (manifest_find(&store, &m, walk.category, id, &e) == STORE_NOT_FOUND) {
            if (clip_remove(&store, walk.category, id) != STORE_OK) return die("cannot remove a clip");
            printf("removed %s %u\n", clip_category_names[walk.category], id);
            removed++;
        }
    for (uint16_t i = 0; i < m.hdr.count; i++) {
        clip_header_t dev;
        if (manifest_entry(&store, &m, i, &e) != STORE_OK) return die("cannot read the manifest");
        if (on_device(e.category, e.id, &dev) && dev.crc32 == e.crc32) { same++; continue; }
        snprintf(path, sizeof path, "%s/audio/%s/%03u.ima", dir, clip_category_names[e.category], e.id);
        f = fopen(path, "rb");
        if (!f || fread(&h, sizeof h, 1, f) != 1 || h.crc32 != e.crc32) return die(path);
        store_status_t st = clip_put_begin(&store, e.category, e.id, &h);
        if (st == STORE_OK) st = send_file(f);
        fclose(f);
        if (st != STORE_OK) return die(st == STORE_FULL ? "partition is full" : "clip rejected");
        printf("sent %s %u\n", clip_category_names[e.category], e.id);
        sent++;
    }
    manifest_close(&store, &m);
    if (flash_sim_save(img)) return die("cannot save the flash image");
    printf("set %08x: %d clip(s) sent, %d unchanged, %d removed\n", mh.crc32, sent, same, removed);
    return 0;
}

static int cmd_list(const char *img)
{
    uint32_t used = 0;
    if (flash_sim_load(img)) return die("flash image is not 64 MB");
    if (clip_store_mount(&store) != STORE_OK) return die("partition does not mount");
    for (uint8_t c = 0; c < CLIP_CATEGORIES; c++)
        for (uint32_t id = 0; id <= 999; id++) {
            clip_header_t h;
            if (on_device(c, (uint16_t)id, &h))
                printf("%-5s %3u  %6.2f s  crc %08x  %s\n", clip_category_names[c], id, h.frame_count * 0.02, h.crc32, h.label);
        }
    if (clip_store_used_blocks(&store, &used) != STORE_OK) return die("cannot read the partition");
    printf("%u of %u blocks used\n", used, CLIP_PART_SIZE / FLASH_SECTOR_SIZE);
    return 0;
}

static int prepare(const char *img, char **ids)
{
    uint16_t id[PLAYER_CLIPS];
    for (size_t i = 0; i < PLAYER_CLIPS; i++) id[i] = (uint16_t)strtoul(ids[i], NULL, 10);
    if (flash_sim_load(img)) return die("flash image is not 64 MB");
    const bool ok = clip_store_mount(&store) == STORE_OK;
    if (!ok) fprintf(stderr, "partition does not mount, using the fallback tone\n");
    player_start(&player, ok ? &store : NULL, id, &config);
    if (ok && player.missing_clips) fprintf(stderr, "%u clip(s) missing or damaged, skipped\n", player.missing_clips);
    player_service(&player);                    /* prefill before the call is answered */
    return 0;
}

static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static int cmd_play(const char *img, char **ids, const char *out)
{
    uint8_t frame[FRAME_PCM_BYTES], h[44] = "RIFF....WAVEfmt ";
    uint32_t bytes = 0;
    if (prepare(img, ids)) return 1;
    FILE *f = fopen(out, "wb");
    if (!f) return die("cannot write the WAV file");
    fwrite(h, 1, sizeof h, f);
    for (player_service(&player); !player_finished(&player); player_service(&player)) {
        player_pull(&player, frame, sizeof frame);
        fwrite(frame, 1, sizeof frame, f);
        bytes += sizeof frame;
    }
    put32(h + 4, 36 + bytes);
    put32(h + 16, 16);
    put32(h + 20, 1 | 1u << 16);                /* PCM, mono */
    put32(h + 24, 16000);
    put32(h + 28, 32000);
    put32(h + 32, 2 | 16u << 16);
    memcpy(h + 36, "data", 4);
    put32(h + 40, bytes);
    rewind(f);
    fwrite(h, 1, sizeof h, f);
    fclose(f);
    player_stop(&player);
    printf("%s: %.2f s, underrun bytes %u\n", out, bytes / 32000.0, player.underrun_bytes);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 4 && !strcmp(argv[1], "image")) return cmd_image(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "sync")) return cmd_sync(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "list")) return cmd_list(argv[2]);
    if (argc == 7 && !strcmp(argv[1], "play")) return cmd_play(argv[2], argv + 3, argv[6]);
    fprintf(stderr, "usage: gsm_poc image FLASH.img CLIPS.lfs\n"
                    "       gsm_poc sync FLASH.img DIR\n"
                    "       gsm_poc list FLASH.img\n"
                    "       gsm_poc play FLASH.img AREA ZONE ALARM OUT.wav\n");
    return 2;
}
