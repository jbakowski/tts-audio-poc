/* The manifest: which clips belong on the device, with the size and CRC of each.
 *
 * An update sends the manifest first. The device then finds out by itself what it still needs and
 * what is no longer wanted, and goes on from there after an interruption. Until every clip matches,
 * the set is incomplete, and that also shows after a restart.
 *
 * A set is identified by the manifest's own CRC: the same number means the same clips. */
#ifndef CLIP_SET_H
#define CLIP_SET_H
#include "clip_store.h"

#define MANIFEST_PATH     "audio/manifest.bin"
#define MANIFEST_MAGIC    0x4E414D43u             /* "CMAN" */
#define MANIFEST_VERSION  1u

/* Little-endian, written by tools/pack.py. The entries follow, in order of category and number. */
typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  reserved;
    uint16_t count;
    uint32_t crc32;                               /* fields above, then the entries */
} manifest_header_t;
typedef struct {
    uint8_t  category;
    uint8_t  reserved;
    uint16_t id;
    uint32_t size;                                /* of the file, in bytes */
    uint32_t crc32;                               /* as in the clip's header */
} manifest_entry_t;
_Static_assert(sizeof(manifest_header_t) == 12 && sizeof(manifest_entry_t) == 12, "manifest layout");

typedef struct {
    lfs_file_t file;
    struct lfs_file_config cfg;
    uint8_t cache[CLIP_CACHE_SIZE];
    manifest_header_t hdr;
    bool is_open;
} manifest_reader_t;

/* Replaces the manifest: begin, then the entries with clip_put_write(), then clip_put_commit().
 * Commit refuses a manifest that is damaged, out of order or too large for the partition. */
store_status_t manifest_put_begin(clip_store_t *s, const manifest_header_t *h);

/* Opens and validates the manifest. While one is open it cannot be replaced, but clips can.
 * A zeroed reader is a closed one. */
store_status_t manifest_open(clip_store_t *s, manifest_reader_t *m);
store_status_t manifest_entry(clip_store_t *s, manifest_reader_t *m, uint16_t index, manifest_entry_t *e);
store_status_t manifest_find(clip_store_t *s, manifest_reader_t *m, uint8_t category, uint16_t id, manifest_entry_t *e);
void manifest_close(clip_store_t *s, manifest_reader_t *m);

typedef enum { CLIP_CURRENT, CLIP_MISSING, CLIP_OTHER_VERSION, CLIP_DAMAGED } clip_state_t;
extern const char *const clip_state_names[];

/* Quick check of one clip: its size and the CRC in its header. Does not read the audio. */
clip_state_t clip_state(clip_store_t *s, clip_reader_t *r, const manifest_entry_t *e);

/* Every clip on the device, one per call; STORE_NOT_FOUND at the end. Start with a zeroed walk.
 * The clip just returned may be removed. */
typedef struct { lfs_dir_t dir; uint8_t category; bool is_open; } clip_walk_t;
store_status_t clip_walk(clip_store_t *s, clip_walk_t *w, uint16_t *id);
void clip_walk_end(clip_store_t *s, clip_walk_t *w);

/* For clip_put_commit(): checks a manifest that has just been written. */
store_status_t manifest_validate(clip_store_t *s, lfs_file_t *f, manifest_header_t *h);
#endif
