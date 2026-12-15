/* 64 MB NOR in memory, with the faults we want to provoke. */
#ifndef FLASH_SIM_H
#define FLASH_SIM_H
#include <stdbool.h>
#include "flash_if.h"
#define FLASH_SIM_SIZE (64u * 1024u * 1024u)

extern uint8_t *flash_sim_mem;
void flash_sim_init(void);                       /* erased chip */
int  flash_sim_load(const char *path);           /* missing file = erased chip */
int  flash_sim_save(const char *path);
void flash_sim_set_busy(bool busy);              /* as during an erase; a read now is an error */
void flash_sim_fail_reads(bool fail);           /* broken bus or chip */
void flash_sim_cut_power_after(long ops);        /* the op after this many is torn; -1 = never */
void flash_sim_power_on(void);
bool flash_sim_is_dead(void);

typedef struct { uint32_t reads, read_bytes, programs, erases; } flash_sim_stats_t;
extern flash_sim_stats_t flash_sim_stats;        /* counts every operation; reset it yourself */
#endif
