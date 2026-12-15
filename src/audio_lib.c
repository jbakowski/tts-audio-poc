#include "audio_lib.h"
#include "audio_codec.h"
#include "crc32.h"
#include "flash_if.h"

#define CHUNK      256u
#define HDR_SIZE   ((uint32_t)sizeof(audio_lib_header_t))
#define ENTRY_SIZE ((uint32_t)sizeof(audio_entry_t))

uint32_t audio_lib_header_crc(const audio_lib_header_t *h)
{
    return crc32_update(0, h, offsetof(audio_lib_header_t, header_crc32));
}

static bool header_ok(const audio_lib_header_t *h)
{
    if (h->magic != AUDIO_LIB_MAGIC || h->header_crc32 != audio_lib_header_crc(h)) return false;
    if (h->format_version != AUDIO_LIB_VERSION || !audio_codec_get(h->codec_id)) return false;
    if (h->total_length < HDR_SIZE || h->total_length > AUDIO_SLOT_SIZE) return false;
    return h->entry_count <= (h->total_length - HDR_SIZE) / ENTRY_SIZE;
}

static lib_status_t flash_crc(uint32_t addr, uint32_t len, uint32_t *crc)
{
    uint8_t buf[CHUNK];
    *crc = 0;
    while (len) {
        uint32_t n = len < CHUNK ? len : CHUNK;
        if (flash_read(addr, buf, n) != FLASH_OK) return LIB_FLASH_ERROR;
        *crc = crc32_update(*crc, buf, n);
        addr += n;
        len -= n;
    }
    return LIB_OK;
}

lib_status_t audio_lib_open(audio_lib_t *lib)
{
    static const uint32_t slots[2] = { AUDIO_SLOT0_ADDR, AUDIO_SLOT1_ADDR };
    bool found = false;

    for (size_t i = 0; i < 2; i++) {
        audio_lib_header_t h;
        if (flash_read(slots[i], &h, sizeof h) != FLASH_OK) return LIB_FLASH_ERROR;
        if (!header_ok(&h)) continue;
        /* Signed difference keeps working when the sequence number wraps. */
        if (found && (int32_t)(h.sequence - lib->hdr.sequence) <= 0) continue;
        lib->hdr = h;
        lib->slot_addr = slots[i];
        lib->audio_addr = slots[i] + HDR_SIZE + h.entry_count * ENTRY_SIZE;
        found = true;
    }
    return found ? LIB_OK : LIB_NONE;
}

lib_status_t audio_lib_find(const audio_lib_t *lib, uint8_t category, uint16_t id, audio_entry_t *out)
{
    uint32_t audio_len = lib->hdr.total_length - (lib->audio_addr - lib->slot_addr);
    uint32_t frame_bytes = audio_codec_get(lib->hdr.codec_id)->frame_bytes;

    for (uint32_t i = 0; i < lib->hdr.entry_count; i++) {
        audio_entry_t e;
        if (flash_read(lib->slot_addr + HDR_SIZE + i * ENTRY_SIZE, &e, sizeof e) != FLASH_OK)
            return LIB_FLASH_ERROR;
        if (e.category != category || e.id != id) continue;
        uint32_t len = e.frame_count * frame_bytes;
        if (len == 0 || len > audio_len || e.offset > audio_len - len) return LIB_BAD;
        *out = e;
        return LIB_OK;
    }
    return LIB_NOT_FOUND;
}

lib_status_t audio_lib_check_clip(const audio_lib_t *lib, const audio_entry_t *e)
{
    uint32_t crc;
    uint32_t len = e->frame_count * audio_codec_get(lib->hdr.codec_id)->frame_bytes;
    lib_status_t st = flash_crc(lib->audio_addr + e->offset, len, &crc);
    if (st != LIB_OK) return st;
    return crc == e->crc32 ? LIB_OK : LIB_BAD;
}

lib_status_t audio_lib_update_begin(audio_lib_update_t *u, const audio_lib_header_t *image_header)
{
    audio_lib_t active;
    if (!header_ok(image_header)) return LIB_BAD;

    lib_status_t st = audio_lib_open(&active);
    if (st == LIB_FLASH_ERROR) return st;
    u->hdr = *image_header;
    u->written = 0;
    if (st == LIB_OK) {
        u->slot_addr = active.slot_addr == AUDIO_SLOT0_ADDR ? AUDIO_SLOT1_ADDR : AUDIO_SLOT0_ADDR;
        u->hdr.sequence = active.hdr.sequence + 1;
    } else {
        u->slot_addr = AUDIO_SLOT0_ADDR;
        u->hdr.sequence = 1;
    }
    u->hdr.header_crc32 = audio_lib_header_crc(&u->hdr);

    /* The block holding the old header goes first. */
    for (uint32_t off = 0; off < u->hdr.total_length; off += FLASH_BLOCK_SIZE)
        if (flash_erase_block(u->slot_addr + off) != FLASH_OK) return LIB_FLASH_ERROR;
    return LIB_OK;
}

lib_status_t audio_lib_update_write(audio_lib_update_t *u, const void *data, size_t len)
{
    const uint8_t *p = data;
    if (len > u->hdr.total_length - HDR_SIZE - u->written) return LIB_TOO_BIG;
    while (len) {
        uint32_t addr = u->slot_addr + HDR_SIZE + u->written;
        size_t n = FLASH_PAGE_SIZE - addr % FLASH_PAGE_SIZE;
        if (n > len) n = len;
        if (flash_program(addr, p, n) != FLASH_OK) return LIB_FLASH_ERROR;
        p += n;
        len -= n;
        u->written += (uint32_t)n;
    }
    return LIB_OK;
}

lib_status_t audio_lib_update_commit(audio_lib_update_t *u)
{
    uint32_t crc, len = u->hdr.total_length - HDR_SIZE;
    if (u->written != len) return LIB_BAD;
    lib_status_t st = flash_crc(u->slot_addr + HDR_SIZE, len, &crc);
    if (st != LIB_OK) return st;
    if (crc != u->hdr.payload_crc32) return LIB_BAD;
    return flash_program(u->slot_addr, &u->hdr, sizeof u->hdr) == FLASH_OK ? LIB_OK : LIB_FLASH_ERROR;
}
