#ifndef CRC32_H
#define CRC32_H
#include <stddef.h>
#include <stdint.h>
/* Same CRC as zlib. Start with 0 and feed the result back in to continue. */
uint32_t crc32_update(uint32_t crc, const void *data, size_t len);
#endif
