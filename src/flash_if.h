/* Flash access used by the portable code. Host: flash_sim.c. Target: SPI NOR driver. */
#ifndef FLASH_IF_H
#define FLASH_IF_H
#include <stddef.h>
#include <stdint.h>

#define FLASH_PAGE_SIZE   256u
#define FLASH_BLOCK_SIZE  65536u

typedef enum { FLASH_OK = 0, FLASH_BUSY, FLASH_ERROR } flash_status_t;

flash_status_t flash_read(uint32_t addr, void *buf, size_t len);
/* Must not cross a page boundary. Can only clear bits, like real NOR. */
flash_status_t flash_program(uint32_t addr, const void *buf, size_t len);
flash_status_t flash_erase_block(uint32_t addr);
#endif
