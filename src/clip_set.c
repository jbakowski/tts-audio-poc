#include "clip_set.h"
#include <stdio.h>
#include <string.h>
#include "crc32.h"
#include "flash_if.h"

#define HDR_SIZE    ((uint32_t)sizeof(manifest_header_t))
#define ENTRY_SIZE  ((uint32_t)sizeof(manifest_entry_t))

/* Space for one set: a clip is replaced by writing the new one first, and littlefs needs blocks for
 * folders. Measured: 18 blocks for 300 clips. */
#define BLOCK_DATA       (FLASH_SECTOR_SIZE - 8u)
#define METADATA_BLOCKS  24u

const char *const clip_state_names[] = { "ok", "missing", "other version", "DAMAGED" };

static uint32_t order(const manifest_entry_t *e) { return (uint32_t)e->category << 16 | e->id; }

store_status_t manifest_validate(clip_store_t *s, lfs_file_t *f, manifest_header_t *h)
{
    manifest_entry_t e;
    uint32_t blocks = 0, largest = 0, last = 0;
    lfs_ssize_t n = lfs_file_read(&s->lfs, f, h, HDR_SIZE);
    if (n < 0) return STORE_ERROR;
    if (n != (lfs_ssize_t)HDR_SIZE || h->magic != MANIFEST_MAGIC || h->version != MANIFEST_VERSION ||
        lfs_file_size(&s->lfs, f) != (lfs_soff_t)(HDR_SIZE + h->count * ENTRY_SIZE))
        return STORE_BAD;
    uint32_t crc = crc32_update(0, h, offsetof(manifest_header_t, crc32));
    for (uint16_t i = 0; i < h->count; i++) {
        if (lfs_file_read(&s->lfs, f, &e, ENTRY_SIZE) != (lfs_ssize_t)ENTRY_SIZE) return STORE_ERROR;
        crc = crc32_update(crc, &e, ENTRY_SIZE);
        if (e.category >= CLIP_CATEGORIES || (i && order(&e) <= last) || e.size > CLIP_PART_SIZE) return STORE_BAD;
        last = order(&e);
        const uint32_t b = (e.size + BLOCK_DATA - 1u) / BLOCK_DATA;
        blocks += b;
        if (b > largest) largest = b;
    }
    if (crc != h->crc32) return STORE_BAD;
    return blocks + largest + METADATA_BLOCKS > CLIP_PART_SIZE / FLASH_SECTOR_SIZE ? STORE_FULL : STORE_OK;
}

store_status_t manifest_open(clip_store_t *s, manifest_reader_t *m)
{
    if (!s->mounted) return STORE_NO_FS;
    if (m->is_open) return STORE_IN_USE;
    memset(m, 0, sizeof *m);
    m->cfg.buffer = m->cache;
    const int err = lfs_file_opencfg(&s->lfs, &m->file, MANIFEST_PATH, LFS_O_RDONLY, &m->cfg);
    if (err) return err == LFS_ERR_NOENT ? STORE_NOT_FOUND : STORE_ERROR;
    m->is_open = true;
    s->open_manifests++;
    const store_status_t st = manifest_validate(s, &m->file, &m->hdr);
    if (st != STORE_OK) manifest_close(s, m);
    return st;
}

void manifest_close(clip_store_t *s, manifest_reader_t *m)
{
    if (!m->is_open) return;
    (void)lfs_file_close(&s->lfs, &m->file);
    m->is_open = false;
    s->open_manifests--;
}

store_status_t manifest_entry(clip_store_t *s, manifest_reader_t *m, uint16_t index, manifest_entry_t *e)
{
    if (index >= m->hdr.count) return STORE_NOT_FOUND;
    if (lfs_file_seek(&s->lfs, &m->file, (lfs_soff_t)(HDR_SIZE + index * ENTRY_SIZE), LFS_SEEK_SET) < 0) return STORE_ERROR;
    return lfs_file_read(&s->lfs, &m->file, e, ENTRY_SIZE) == (lfs_ssize_t)ENTRY_SIZE ? STORE_OK : STORE_ERROR;
}

store_status_t manifest_find(clip_store_t *s, manifest_reader_t *m, uint8_t category, uint16_t id, manifest_entry_t *e)
{
    const uint32_t want = (uint32_t)category << 16 | id;
    uint16_t lo = 0, hi = m->hdr.count;
    while (lo < hi) {
        const uint16_t mid = (uint16_t)(lo + (hi - lo) / 2);
        const store_status_t st = manifest_entry(s, m, mid, e);
        if (st != STORE_OK) return st;
        if (order(e) == want) return STORE_OK;
        if (order(e) < want) lo = (uint16_t)(mid + 1); else hi = mid;
    }
    return STORE_NOT_FOUND;
}

clip_state_t clip_state(clip_store_t *s, clip_reader_t *r, const manifest_entry_t *e)
{
    const store_status_t st = clip_open(s, r, e->category, e->id);
    if (st == STORE_NOT_FOUND) return CLIP_MISSING;
    if (st != STORE_OK) return CLIP_DAMAGED;
    const bool same = r->hdr.crc32 == e->crc32 && r->audio_bytes + sizeof(clip_header_t) == e->size;
    clip_close(s, r);
    return same ? CLIP_CURRENT : CLIP_OTHER_VERSION;
}

store_status_t clip_walk(clip_store_t *s, clip_walk_t *w, uint16_t *id)
{
    if (!s->mounted) return STORE_NO_FS;
    for (;;) {
        struct lfs_info info;
        if (!w->is_open) {
            char path[CLIP_PATH_SIZE];
            if (w->category >= CLIP_CATEGORIES) return STORE_NOT_FOUND;
            snprintf(path, sizeof path, "audio/%s", clip_category_names[w->category]);
            const int err = lfs_dir_open(&s->lfs, &w->dir, path);
            if (err == LFS_ERR_NOENT) { w->category++; continue; }
            if (err) return STORE_ERROR;
            w->is_open = true;
        }
        const int n = lfs_dir_read(&s->lfs, &w->dir, &info);
        if (n > 0 && (info.type != LFS_TYPE_REG || !clip_parse_name(info.name, id))) continue;
        if (n > 0) return STORE_OK;
        clip_walk_end(s, w);
        if (n < 0) return STORE_ERROR;
        w->category++;
    }
}

void clip_walk_end(clip_store_t *s, clip_walk_t *w)
{
    if (w->is_open) (void)lfs_dir_close(&s->lfs, &w->dir);
    w->is_open = false;
}
