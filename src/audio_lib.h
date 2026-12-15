/* Audio library in external flash: two slots, newest valid one wins. Little-endian on flash. */
#ifndef AUDIO_LIB_H
#define AUDIO_LIB_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUDIO_SLOT0_ADDR      0x00100000u
#define AUDIO_SLOT1_ADDR      0x01900000u
#define AUDIO_SLOT_SIZE       (24u * 1024u * 1024u)
#define AUDIO_LIB_MAGIC       0x424C4147u          /* "GALB" */
#define AUDIO_LIB_VERSION     1u

typedef struct {
    uint32_t magic;
    uint16_t format_version;
    uint8_t  codec_id;
    uint8_t  reserved;
    uint32_t sequence;          /* highest valid sequence is active */
    uint32_t entry_count;
    uint32_t total_length;      /* header + index + audio */
    uint32_t payload_crc32;     /* index + audio */
    uint32_t header_crc32;      /* all fields above */
} audio_lib_header_t;

typedef struct {
    uint8_t  category;          /* 'A', 'B', 'C' */
    uint8_t  flags;
    uint16_t id;
    uint32_t offset;            /* from the start of the audio data */
    uint16_t frame_count;       /* 20 ms each */
    uint16_t gap_after_ms;
    uint32_t crc32;
} audio_entry_t;

_Static_assert(sizeof(audio_lib_header_t) == 28, "header layout");
_Static_assert(sizeof(audio_entry_t) == 16, "entry layout");

typedef struct {
    audio_lib_header_t hdr;
    uint32_t slot_addr;
    uint32_t audio_addr;
} audio_lib_t;

typedef enum { LIB_OK = 0, LIB_NONE, LIB_NOT_FOUND, LIB_BAD, LIB_FLASH_ERROR, LIB_TOO_BIG } lib_status_t;

lib_status_t audio_lib_open(audio_lib_t *lib);
lib_status_t audio_lib_find(const audio_lib_t *lib, uint8_t category, uint16_t id, audio_entry_t *out);
lib_status_t audio_lib_check_clip(const audio_lib_t *lib, const audio_entry_t *e);

/* Update: begin erases the inactive slot, write streams the payload, commit verifies it
 * and writes the header last. The active library stays untouched throughout. */
typedef struct {
    audio_lib_header_t hdr;
    uint32_t slot_addr;
    uint32_t written;
} audio_lib_update_t;

lib_status_t audio_lib_update_begin(audio_lib_update_t *u, const audio_lib_header_t *image_header);
lib_status_t audio_lib_update_write(audio_lib_update_t *u, const void *data, size_t len);
lib_status_t audio_lib_update_commit(audio_lib_update_t *u);

uint32_t audio_lib_header_crc(const audio_lib_header_t *h);
#endif
