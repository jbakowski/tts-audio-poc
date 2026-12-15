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

/* Optional hooks for a simulation that runs in real time. */
typedef enum { FLASH_OP_READ, FLASH_OP_PROGRAM, FLASH_OP_ERASE } flash_op_t;
extern void (*flash_sim_spend_time)(flash_op_t op, uint32_t bytes);  /* after every operation */
extern void (*flash_sim_wait_ready)(void);       /* a read while busy waits here instead of failing */
extern void (*flash_sim_power_lost)(void);       /* called when the power cut happens; need not return */

typedef struct { uint32_t reads, read_bytes, programs, erases; } flash_sim_stats_t;
extern flash_sim_stats_t flash_sim_stats;        /* counts every operation; reset it yourself */
#endif
