/* Flash access used by the portable code. Host: flash_sim.c. Target: SPI NOR driver. */
#ifndef FLASH_IF_H
#define FLASH_IF_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FLASH_PAGE_SIZE    256u
#define FLASH_SECTOR_SIZE  4096u                  /* smallest erase */

typedef enum { FLASH_OK = 0, FLASH_ERROR } flash_status_t;

/* True while the chip erases or programs. Check it before starting a read that must not wait. */
bool flash_is_busy(void);
/* Must wait until the chip is ready. Never report "busy" as an error: littlefs marks its cache
 * as valid before it reads, so a retry after a failed read would return stale data. */
flash_status_t flash_read(uint32_t addr, void *buf, size_t len);
/* Must not cross a page boundary. Can only clear bits, like real NOR. */
flash_status_t flash_program(uint32_t addr, const void *buf, size_t len);
flash_status_t flash_erase_sector(uint32_t addr);
#endif
