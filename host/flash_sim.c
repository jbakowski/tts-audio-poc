#include "flash_sim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t *flash_sim_mem;
flash_sim_stats_t flash_sim_stats;
static bool busy, dead, fail_reads;
static long ops_left = -1;

void flash_sim_init(void)
{
    if (!flash_sim_mem) flash_sim_mem = malloc(FLASH_SIM_SIZE);
    if (!flash_sim_mem) abort();
    memset(flash_sim_mem, 0xFF, FLASH_SIM_SIZE);
    busy = dead = fail_reads = false;
    ops_left = -1;
}

int flash_sim_load(const char *path)
{
    flash_sim_init();
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(flash_sim_mem, 1, FLASH_SIM_SIZE, f);
    fclose(f);
    return n == FLASH_SIM_SIZE ? 0 : -1;
}

int flash_sim_save(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = fwrite(flash_sim_mem, 1, FLASH_SIM_SIZE, f);
    return fclose(f) == 0 && n == FLASH_SIM_SIZE ? 0 : -1;
}

void flash_sim_set_busy(bool b) { busy = b; }
void flash_sim_fail_reads(bool f) { fail_reads = f; }
void flash_sim_cut_power_after(long n) { ops_left = n; }
void flash_sim_power_on(void) { dead = false; ops_left = -1; }
bool flash_sim_is_dead(void) { return dead; }
bool flash_is_busy(void) { return busy; }

/* True when this operation is the one interrupted by the power cut. */
static bool torn(void)
{
    if (ops_left < 0) return false;
    if (ops_left-- > 0) return false;
    dead = true;
    return true;
}

flash_status_t flash_read(uint32_t addr, void *buf, size_t len)
{
    if (dead || addr > FLASH_SIM_SIZE || len > FLASH_SIM_SIZE - addr) return FLASH_ERROR;
    if (fail_reads) return FLASH_ERROR;
    if (busy) return FLASH_ERROR;                /* the real driver waits; the player must not get here */
    flash_sim_stats.reads++;
    flash_sim_stats.read_bytes += (uint32_t)len;
    memcpy(buf, flash_sim_mem + addr, len);
    return FLASH_OK;
}

flash_status_t flash_program(uint32_t addr, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    if (dead || addr >= FLASH_SIM_SIZE || len == 0 || addr % FLASH_PAGE_SIZE + len > FLASH_PAGE_SIZE)
        return FLASH_ERROR;
    flash_sim_stats.programs++;
    if (torn()) {                                /* some bits programmed, some not */
        for (size_t i = 0; i < len; i++) flash_sim_mem[addr + i] &= (uint8_t)(p[i] | rand());
        return FLASH_ERROR;
    }
    for (size_t i = 0; i < len; i++) flash_sim_mem[addr + i] &= p[i];
    return FLASH_OK;
}

flash_status_t flash_erase_sector(uint32_t addr)
{
    if (dead || addr >= FLASH_SIM_SIZE || addr % FLASH_SECTOR_SIZE) return FLASH_ERROR;
    flash_sim_stats.erases++;
    if (torn()) {                                /* some bits erased, some not */
        for (size_t i = 0; i < FLASH_SECTOR_SIZE; i++) flash_sim_mem[addr + i] |= (uint8_t)rand();
        return FLASH_ERROR;
    }
    memset(flash_sim_mem + addr, 0xFF, FLASH_SECTOR_SIZE);
    return FLASH_OK;
}
