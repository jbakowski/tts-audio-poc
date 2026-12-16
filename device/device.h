/* Simulated device: one Linux process running FreeRTOS tasks, as the firmware would.
 *
 *   shell (2)   UART commands                upload (1)  background clip upload
 *   call  (3)   call state machine           modem (3)   AT port, SIM, network
 *   decoder (4) flash -> ADPCM -> PCM ring   usb (5)     PCM ring -> module, at its pace
 *
 * Tasks are interrupted by signals, possibly inside libc. So tasks never use malloc or stdio:
 * only vsnprintf without floats, and plain system calls. */
#ifndef DEVICE_H
#define DEVICE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "stream_buffer.h"
#include "clip_set.h"
#include "clip_store.h"
#include "player.h"

/* ---- main.c ---- */
extern char **device_argv;
uint32_t uptime_ms(void);                        /* real time, not FreeRTOS ticks */
void die(const char *what) __attribute__((noreturn));
void device_exit(int code) __attribute__((noreturn));

/* ---- io.c: UART and module ports; "interrupts" are the tick hook ---- */
typedef struct { const char *at_path, *pcm_path; bool uart_pty; } io_config_t;
extern StreamBufferHandle_t uart_rx, at_rx, pcm_rx;
extern volatile bool uart_closed;                /* end of input on stdin */
extern bool uart_is_terminal;
void io_init(const io_config_t *cfg);
void io_restore_terminal(void);
void uart_write(const void *data, size_t len);
bool module_open(void);
void module_close(void);
bool module_lost(void);
bool at_write(const char *text);
bool pcm_write(const void *data, size_t len);

/* ---- console.c: line editor, output ---- */
void console_init(bool plain);
void console_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool console_read(char *line, size_t size);      /* false at end of input */

/* ---- shell.c ---- */
void shell_task(void *arg);

/* Tab completion. The shell offers candidates; the console compares them with the typed word. */
typedef struct {
    const char *word;                            /* what has been typed of the last word */
    bool list;                                   /* print the matches */
    unsigned count;
    char common[96];                             /* the longest start all matches share */
    char suffix;                                 /* typed after a single match: space or slash */
} completion_t;
void shell_complete(const char *line, completion_t *c);
int shell_category(const char *word);             /* area, zone or alarm, or the start of one; -1 if not */
extern char shell_cwd[];

/* ---- storage.c: the clip store and its mutex ---- */
extern clip_store_t store;
void storage_init(const char *image_path);
bool storage_lock(uint32_t timeout_ms);
void storage_unlock(void);
/* Checks a stored clip's CRC, giving other tasks a turn after every chunk. One reader per task. */
store_status_t storage_check(clip_reader_t *r, uint8_t category, uint16_t id, clip_header_t *h);
/* Compares the stored clips with the manifest, one clip per turn. full also reads all audio.
 * show prints every difference. STORE_NOT_FOUND: there is no manifest. */
typedef struct { uint32_t set; unsigned clips, missing, other, damaged, extra; } set_report_t;
store_status_t storage_check_set(bool full, bool show, set_report_t *out);
bool set_complete(const set_report_t *r);
clip_state_t storage_clip_state(clip_reader_t *r, const manifest_entry_t *e, bool full);
void storage_boot_report(void);
void storage_set_report(void);

/* ---- audio.c ---- */
typedef struct { uint32_t underrun_ms, missing, buffered_ms, lowest_buffer_ms; bool read_failed; } audio_stats_t;
extern player_config_t audio_config;
typedef struct { uint32_t bytes_in, bytes_out, ms, longest_gap_ms; } pcm_stats_t;   /* of the last call */
extern volatile bool audio_pace_timer;           /* send by the clock, for a module that sends no audio */
pcm_stats_t audio_pcm_stats(void);
void audio_init(void);
void audio_prepare(uint32_t call, const uint16_t ids[PLAYER_CLIPS]);     /* answers with EV_PREPARED */
void audio_stream(bool on);                                              /* EV_PLAYED when the message is over */
void audio_stop(void);
audio_stats_t audio_stats(void);

/* ---- call.c ---- */
typedef enum {
    EV_START, EV_HANGUP, EV_RAW, EV_PREPARED, EV_PLAYED, EV_PCM_LOST, EV_MODULE_UP, EV_MODULE_DOWN,
    EV_AT_OK, EV_AT_ERROR, EV_ANSWERED, EV_REMOTE_END, EV_BUSY
} event_type_t;
typedef struct {
    event_type_t type;
    uint32_t call;                               /* call number, for audio events */
    uint32_t missing;
    uint8_t outdated;                            /* EV_PREPARED: bit per category, not the clip in the manifest */
    char labels[PLAYER_CLIPS][CLIP_LABEL_SIZE];  /* EV_PREPARED: empty for a missing clip */
    uint16_t ids[PLAYER_CLIPS];
    char number[21];
    const char *text;                            /* EV_RAW: an AT command from the shell */
    TaskHandle_t reply_to;
} event_t;
typedef enum { REPLY_OK = 1, REPLY_NO_MODULE, REPLY_BUSY, REPLY_NO_CALL, REPLY_ERROR, REPLY_SILENT } call_reply_t;
typedef struct {
    const char *state;
    bool active, playing, starting;
    uint16_t ids[PLAYER_CLIPS];
    char number[21];
    uint32_t state_ms, made, played;
} call_status_t;
extern uint32_t call_ring_timeout_ms;
void call_init(void);
void call_post(const event_t *e);
call_reply_t call_request(event_t *e);           /* EV_START, EV_HANGUP or EV_RAW, from the shell */
call_status_t call_status(void);

/* ---- modem.c: module start-up, SIM, network, AT traffic ---- */
typedef struct {
    char at_path[128], pcm_path[128], log_path[128];
    char pin[9], number[21];                     /* default phone number */
    char audio_format[48], audio_start[48], audio_stop[48];
    bool real;                                   /* settings were given: this is not tools/phone.py */
} modem_config_t;
typedef struct {
    const char *state;
    char model[40], firmware[48], network[48];
    int signal_dbm, tries;                       /* 0: unknown; PIN tries left, -1: unknown */
} modem_info_t;
typedef enum { PIN_SENT, PIN_NOT_NEEDED, PIN_LAST_TRY } pin_reply_t;
extern modem_config_t modem_config;
extern modem_info_t modem_info;
extern volatile bool modem_log_console, modem_show_answers;
void modem_load_config(const char *path);        /* before the scheduler starts */
bool modem_pin_valid(const char *pin);
void modem_init(void);
void modem_send(const char *cmd);
void modem_note(const char *mark, const char *text);
pin_reply_t modem_pin(const char *pin, bool force);
bool modem_restart(void);

/* ---- sim.c: things only a simulator can do ---- */
void sim_init(void);
void sim_command(int argc, char **argv);
extern const char *const sim_names[];            /* for tab completion */
extern const size_t sim_name_count;
bool sim_set_timing(const char *name);
void sim_reboot(const char *reason) __attribute__((noreturn));
#endif
