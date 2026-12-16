/* Voice clips in a littlefs partition: audio/area/001.ima, audio/zone/001.ima, audio/alarm/001.ima
 * One task at a time: with several tasks, guard these calls with a mutex. */
#ifndef CLIP_STORE_H
#define CLIP_STORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lfs.h"

/* The partition ends at 16 MB, so 3-byte flash addresses are enough. */
#define CLIP_PART_ADDR    0x00100000u
#define CLIP_PART_SIZE    (15u * 1024u * 1024u)
#define CLIP_CACHE_SIZE   256u
#define CLIP_LOOKAHEAD    480u                    /* one bit per block: finds free space in one scan */
#define CLIP_NAME_MAX     31u                     /* must match tools/pack.py */

#define CLIP_MAGIC        0x50494C43u             /* "CLIP" */
#define CLIP_VERSION      2u
#define CLIP_LABEL_SIZE   48u

/* A message is one clip of each category, in this order. */
typedef enum { CLIP_AREA, CLIP_ZONE, CLIP_ALARM, CLIP_CATEGORIES } clip_category_t;
extern const char *const clip_category_names[CLIP_CATEGORIES];         /* "area", "zone", "alarm" */

/* At the start of every clip file, little-endian. littlefs protects its metadata but not file
 * contents, so each clip carries its own CRC. */
typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  codec_id;
    uint16_t gap_after_ms;
    uint32_t frame_count;                         /* 20 ms each */
    char     label[CLIP_LABEL_SIZE];              /* what is said, UTF-8, always ends with a zero */
    uint32_t crc32;                               /* fields above, then the audio */
} clip_header_t;
_Static_assert(sizeof(clip_header_t) == 64, "clip header layout");
_Static_assert(CLIP_LOOKAHEAD * 8u >= CLIP_PART_SIZE / 4096u, "lookahead covers the partition");

/* A littlefs update must not change the on-disk format unnoticed: a firmware rollback
 * has to be able to mount the partition. */
_Static_assert(LFS_DISK_VERSION == 0x00020001, "on-disk format changed");

typedef enum {
    STORE_OK = 0,
    STORE_NO_FS,                                  /* mount failed; nothing is formatted */
    STORE_NOT_FOUND,
    STORE_BAD,                                    /* damaged or unknown clip */
    STORE_FULL,
    STORE_IN_USE,                                 /* refused: clips are being played */
    STORE_ERROR
} store_status_t;

typedef struct {
    lfs_file_t file;
    struct lfs_file_config cfg;
    uint8_t cache[CLIP_CACHE_SIZE];
    clip_header_t hdr;
    uint32_t audio_bytes;
    bool is_open;
} clip_reader_t;

typedef struct {
    lfs_t lfs;
    struct lfs_config cfg;
    uint8_t read_cache[CLIP_CACHE_SIZE];
    uint8_t prog_cache[CLIP_CACHE_SIZE];
    uint32_t lookahead[CLIP_LOOKAHEAD / 4u];
    bool mounted;
    uint8_t open_readers, open_manifests;

    /* The one file being written: a clip or the manifest. */
    lfs_file_t put_file;
    struct lfs_file_config put_cfg;
    uint8_t put_cache[CLIP_CACHE_SIZE];
    const char *put_folder;                       /* NULL for the manifest */
    uint16_t put_id;
    uint32_t put_left, put_crc, put_want;         /* bytes to come, CRC so far, CRC expected */
    bool putting;
} clip_store_t;

store_status_t clip_store_mount(clip_store_t *s);
/* Erases everything. Only for production or an explicit request from the configuration app. */
store_status_t clip_store_format(clip_store_t *s);
store_status_t clip_store_unmount(clip_store_t *s);
store_status_t clip_store_used_blocks(clip_store_t *s, uint32_t *used);

#define CLIP_PATH_SIZE 24u
bool clip_path(char out[CLIP_PATH_SIZE], uint8_t category, uint16_t id);
bool clip_parse_name(const char *name, uint16_t *id);                  /* "004.ima" */

/* Opens a clip and checks its header and size. A zeroed reader is a closed one. */
store_status_t clip_open(clip_store_t *s, clip_reader_t *r, uint8_t category, uint16_t id);
store_status_t clip_check(clip_store_t *s, clip_reader_t *r);          /* CRC, then back to the start */
store_status_t clip_read(clip_store_t *s, clip_reader_t *r, void *buf, uint32_t len);
store_status_t clip_rewind(clip_store_t *s, clip_reader_t *r);
void clip_close(clip_store_t *s, clip_reader_t *r);

/* Replaces or adds one clip. The old clip stays in place until commit succeeds. */
store_status_t clip_put_begin(clip_store_t *s, uint8_t category, uint16_t id, const clip_header_t *h);
store_status_t clip_put_write(clip_store_t *s, const void *data, uint32_t len);
store_status_t clip_put_commit(clip_store_t *s);
void clip_put_abort(clip_store_t *s);
store_status_t clip_remove(clip_store_t *s, uint8_t category, uint16_t id);
#endif
