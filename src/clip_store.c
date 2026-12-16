#include "clip_store.h"
#include <stdio.h>
#include <string.h>
#include "audio_codec.h"
#include "clip_set.h"
#include "crc32.h"
#include "flash_if.h"

#define HDR_SIZE  ((uint32_t)sizeof(clip_header_t))
#define TMP_PATH  "new.tmp"

static int bd_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buf, lfs_size_t len)
{
    return flash_read(CLIP_PART_ADDR + block * c->block_size + off, buf, len) == FLASH_OK ? 0 : LFS_ERR_IO;
}

static int bd_prog(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, const void *buf, lfs_size_t len)
{
    const uint8_t *p = buf;
    uint32_t addr = CLIP_PART_ADDR + block * c->block_size + off;
    while (len) {
        uint32_t n = FLASH_PAGE_SIZE - addr % FLASH_PAGE_SIZE;
        if (n > len) n = len;
        if (flash_program(addr, p, n) != FLASH_OK) return LFS_ERR_IO;
        addr += n;
        p += n;
        len -= n;
    }
    return 0;
}

static int bd_erase(const struct lfs_config *c, lfs_block_t block)
{
    return flash_erase_sector(CLIP_PART_ADDR + block * c->block_size) == FLASH_OK ? 0 : LFS_ERR_IO;
}

static int bd_sync(const struct lfs_config *c) { (void)c; return 0; }

static store_status_t from_lfs(int err)
{
    if (err >= 0) return STORE_OK;
    switch (err) {
    case LFS_ERR_NOENT:   return STORE_NOT_FOUND;
    case LFS_ERR_NOSPC:   return STORE_FULL;
    default:              return STORE_ERROR;
    }
}

static void configure(clip_store_t *s)
{
    memset(s, 0, sizeof *s);
    s->cfg.read = bd_read;
    s->cfg.prog = bd_prog;
    s->cfg.erase = bd_erase;
    s->cfg.sync = bd_sync;
    s->cfg.read_size = 16;
    s->cfg.prog_size = 16;
    s->cfg.block_size = FLASH_SECTOR_SIZE;
    s->cfg.block_count = CLIP_PART_SIZE / FLASH_SECTOR_SIZE;
    s->cfg.block_cycles = 500;
    s->cfg.cache_size = CLIP_CACHE_SIZE;
    s->cfg.lookahead_size = CLIP_LOOKAHEAD;
    s->cfg.name_max = CLIP_NAME_MAX;
    s->cfg.read_buffer = s->read_cache;
    s->cfg.prog_buffer = s->prog_cache;
    s->cfg.lookahead_buffer = s->lookahead;
}

store_status_t clip_store_mount(clip_store_t *s)
{
    configure(s);
    s->mounted = lfs_mount(&s->lfs, &s->cfg) == 0;
    return s->mounted ? STORE_OK : STORE_NO_FS;
}

store_status_t clip_store_format(clip_store_t *s)
{
    configure(s);
    if (lfs_format(&s->lfs, &s->cfg) != 0) return STORE_ERROR;
    return clip_store_mount(s);
}

store_status_t clip_store_unmount(clip_store_t *s)
{
    if (!s->mounted) return STORE_NO_FS;
    if (s->open_readers || s->putting) return STORE_IN_USE;
    s->mounted = false;
    return from_lfs(lfs_unmount(&s->lfs));
}

store_status_t clip_store_used_blocks(clip_store_t *s, uint32_t *used)
{
    if (!s->mounted) return STORE_NO_FS;
    lfs_ssize_t n = lfs_fs_size(&s->lfs);
    if (n < 0) return STORE_ERROR;
    *used = (uint32_t)n;
    return STORE_OK;
}

const char *const clip_category_names[CLIP_CATEGORIES] = { "area", "zone", "alarm" };

bool clip_path(char out[CLIP_PATH_SIZE], uint8_t category, uint16_t id)
{
    if (category >= CLIP_CATEGORIES) return false;
    snprintf(out, CLIP_PATH_SIZE, "audio/%s/%03u.ima", clip_category_names[category], id);
    return true;
}

bool clip_parse_name(const char *name, uint16_t *id)
{
    uint32_t v = 0;
    const char *p = name;
    for (; *p >= '0' && *p <= '9' && v < 100000u; p++) v = v * 10u + (uint32_t)(*p - '0');
    if (p == name || v > 65535u || strcmp(p, ".ima")) return false;
    *id = (uint16_t)v;
    return true;
}

static bool header_ok(const clip_header_t *h)
{
    const audio_codec_t *c = audio_codec_get(h->codec_id);
    return h->magic == CLIP_MAGIC && h->version == CLIP_VERSION && c && h->frame_count &&
           h->label[CLIP_LABEL_SIZE - 1] == 0 &&
           h->frame_count <= CLIP_PART_SIZE / c->frame_bytes;
}

static uint32_t audio_size(const clip_header_t *h)
{
    return h->frame_count * audio_codec_get(h->codec_id)->frame_bytes;
}

store_status_t clip_open(clip_store_t *s, clip_reader_t *r, uint8_t category, uint16_t id)
{
    char path[CLIP_PATH_SIZE];
    if (!s->mounted) return STORE_NO_FS;
    if (r->is_open) return STORE_IN_USE;
    if (!clip_path(path, category, id)) return STORE_NOT_FOUND;

    memset(r, 0, sizeof *r);
    r->cfg.buffer = r->cache;
    int err = lfs_file_opencfg(&s->lfs, &r->file, path, LFS_O_RDONLY, &r->cfg);
    if (err) return from_lfs(err);
    r->is_open = true;
    s->open_readers++;

    lfs_ssize_t n = lfs_file_read(&s->lfs, &r->file, &r->hdr, HDR_SIZE);
    store_status_t st = n < 0 ? STORE_ERROR : STORE_OK;
    if (st == STORE_OK && (n != (lfs_ssize_t)HDR_SIZE || !header_ok(&r->hdr) ||
                           lfs_file_size(&s->lfs, &r->file) != (lfs_soff_t)(HDR_SIZE + audio_size(&r->hdr))))
        st = STORE_BAD;
    if (st != STORE_OK) clip_close(s, r);
    else r->audio_bytes = audio_size(&r->hdr);
    return st;
}

store_status_t clip_read(clip_store_t *s, clip_reader_t *r, void *buf, uint32_t len)
{
    return lfs_file_read(&s->lfs, &r->file, buf, len) == (lfs_ssize_t)len ? STORE_OK : STORE_ERROR;
}

store_status_t clip_rewind(clip_store_t *s, clip_reader_t *r)
{
    return lfs_file_seek(&s->lfs, &r->file, (lfs_soff_t)HDR_SIZE, LFS_SEEK_SET) < 0 ? STORE_ERROR : STORE_OK;
}

store_status_t clip_check(clip_store_t *s, clip_reader_t *r)
{
    uint8_t buf[CLIP_CACHE_SIZE];
    uint32_t crc = crc32_update(0, &r->hdr, offsetof(clip_header_t, crc32));
    if (clip_rewind(s, r) != STORE_OK) return STORE_ERROR;
    for (uint32_t left = r->audio_bytes; left; ) {
        uint32_t n = left < sizeof buf ? left : (uint32_t)sizeof buf;
        if (clip_read(s, r, buf, n) != STORE_OK) return STORE_ERROR;
        crc = crc32_update(crc, buf, n);
        left -= n;
    }
    if (crc != r->hdr.crc32) return STORE_BAD;
    return clip_rewind(s, r);
}

void clip_close(clip_store_t *s, clip_reader_t *r)
{
    if (!r->is_open) return;
    (void)lfs_file_close(&s->lfs, &r->file);      /* read-only: nothing to lose */
    r->is_open = false;
    s->open_readers--;
}

/* Starts a new file under a temporary name. header ends with the CRC of the whole file. */
static store_status_t put_begin(clip_store_t *s, const void *header, uint32_t header_size, uint32_t crc, uint32_t to_come)
{
    if (!s->mounted) return STORE_NO_FS;
    if (s->open_readers || s->putting) return STORE_IN_USE;

    /* A leftover from an interrupted write is truncated here. */
    memset(&s->put_cfg, 0, sizeof s->put_cfg);
    s->put_cfg.buffer = s->put_cache;
    int err = lfs_file_opencfg(&s->lfs, &s->put_file, TMP_PATH, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC,
                               &s->put_cfg);
    if (err) return from_lfs(err);
    s->putting = true;
    s->put_left = to_come;
    s->put_want = crc;
    s->put_crc = crc32_update(0, header, header_size - (uint32_t)sizeof crc);
    lfs_ssize_t n = lfs_file_write(&s->lfs, &s->put_file, header, header_size);
    if (n < 0) { clip_put_abort(s); return from_lfs((int)n); }
    return STORE_OK;
}

store_status_t clip_put_begin(clip_store_t *s, uint8_t category, uint16_t id, const clip_header_t *h)
{
    if (category >= CLIP_CATEGORIES || !header_ok(h)) return s->mounted ? STORE_BAD : STORE_NO_FS;
    const store_status_t st = put_begin(s, h, HDR_SIZE, h->crc32, audio_size(h));
    if (st == STORE_OK) { s->put_folder = clip_category_names[category]; s->put_id = id; }
    return st;
}

store_status_t manifest_put_begin(clip_store_t *s, const manifest_header_t *h)
{
    if (h->magic != MANIFEST_MAGIC || h->version != MANIFEST_VERSION) return STORE_BAD;
    const store_status_t st = put_begin(s, h, (uint32_t)sizeof *h, h->crc32, h->count * (uint32_t)sizeof(manifest_entry_t));
    if (st == STORE_OK) s->put_folder = NULL;
    return st;
}

store_status_t clip_put_write(clip_store_t *s, const void *data, uint32_t len)
{
    if (!s->putting) return STORE_ERROR;
    if (s->open_readers) return STORE_IN_USE;     /* a call started: pause the upload */
    if (len > s->put_left) { clip_put_abort(s); return STORE_BAD; }
    lfs_ssize_t n = lfs_file_write(&s->lfs, &s->put_file, data, len);
    if (n < 0) { clip_put_abort(s); return from_lfs((int)n); }
    s->put_crc = crc32_update(s->put_crc, data, len);
    s->put_left -= len;
    return STORE_OK;
}

/* Reads the new manifest back, so a wrong one never replaces a good one. */
static store_status_t check_new_manifest(clip_store_t *s)
{
    manifest_header_t h;
    const int err = lfs_file_opencfg(&s->lfs, &s->put_file, TMP_PATH, LFS_O_RDONLY, &s->put_cfg);
    if (err) return STORE_ERROR;
    const store_status_t st = manifest_validate(s, &s->put_file, &h);
    (void)lfs_file_close(&s->lfs, &s->put_file);
    return st;
}

store_status_t clip_put_commit(clip_store_t *s)
{
    char path[CLIP_PATH_SIZE];
    if (!s->putting) return STORE_ERROR;
    if (s->open_readers || (!s->put_folder && s->open_manifests)) return STORE_IN_USE;
    if (s->put_left || s->put_crc != s->put_want) { clip_put_abort(s); return STORE_BAD; }

    int err = lfs_file_close(&s->lfs, &s->put_file);
    s->putting = false;
    store_status_t st = from_lfs(err);
    if (st == STORE_OK && !s->put_folder) st = check_new_manifest(s);
    for (size_t i = 0; st == STORE_OK && i < (s->put_folder ? 2u : 1u); i++) {
        snprintf(path, sizeof path, i ? "audio/%s" : "audio", s->put_folder);
        err = lfs_mkdir(&s->lfs, path);
        if (err != LFS_ERR_EXIST) st = from_lfs(err);
    }
    if (st == STORE_OK) {
        if (s->put_folder) snprintf(path, sizeof path, "audio/%s/%03u.ima", s->put_folder, s->put_id);
        st = from_lfs(lfs_rename(&s->lfs, TMP_PATH, s->put_folder ? path : MANIFEST_PATH));   /* atomic */
    }
    if (st != STORE_OK) (void)lfs_remove(&s->lfs, TMP_PATH);
    return st;
}

void clip_put_abort(clip_store_t *s)
{
    if (!s->putting) return;
    (void)lfs_file_close(&s->lfs, &s->put_file);
    (void)lfs_remove(&s->lfs, TMP_PATH);
    s->putting = false;
}

store_status_t clip_remove(clip_store_t *s, uint8_t category, uint16_t id)
{
    char path[CLIP_PATH_SIZE];
    if (!s->mounted) return STORE_NO_FS;
    if (s->open_readers || s->putting) return STORE_IN_USE;
    if (!clip_path(path, category, id)) return STORE_NOT_FOUND;
    return from_lfs(lfs_remove(&s->lfs, path));
}
