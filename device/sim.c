/* Simulator-only commands: faults, time, uploads from a host folder, reboot. */
#define _GNU_SOURCE
#include "device.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "flash_sim.h"

static void ok(void) { console_line("OK"); }
static void error(const char *why) { console_line("ERROR: %s", why); }

/* ---- flash timing, from the MX25L51273G datasheet; SPI at 20 MHz ---- */

static uint32_t erase_us, program_us;            /* 0: instant flash */
static bool timed;
static volatile bool op_busy;
static volatile uint32_t busy_until;             /* 'sim flash-busy' */

bool flash_is_busy(void) { return op_busy || (busy_until && (int32_t)(busy_until - uptime_ms()) > 0); }

static void wait_ready(void) { while (flash_is_busy()) vTaskDelay(1); }

static void spend_time(flash_op_t op, uint32_t bytes)
{
    static uint32_t debt_us;                     /* only the holder of the storage mutex gets here */
    if (!timed || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) return;
    debt_us += (bytes + 4u) * 8u / 20u * (op != FLASH_OP_ERASE);
    if (op == FLASH_OP_PROGRAM) debt_us += program_us;
    if (op == FLASH_OP_ERASE) debt_us += erase_us;
    if (debt_us < 1000u) return;
    op_busy = op != FLASH_OP_READ;
    const uint32_t start = uptime_ms(), ms = debt_us / 1000u;
    while (uptime_ms() - start < ms) vTaskDelay(1);
    op_busy = false;
    debt_us %= 1000u;
}

bool sim_set_timing(const char *name)
{
    if (!strcmp(name, "off")) timed = false;
    else if (!strcmp(name, "typical")) { timed = true; erase_us = 30000; program_us = 250; }
    else if (!strcmp(name, "worst")) { timed = true; erase_us = 400000; program_us = 750; }
    else return false;
    return true;
}

/* ---- reboot: restart the whole program; only the flash survives ---- */

void sim_reboot(const char *why)
{
    sigset_t all;
    vTaskDelay(pdMS_TO_TICKS(20));               /* let the console finish */
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, NULL);    /* no tick from here on */
    signal(SIGALRM, SIG_IGN);                    /* also drops a pending one */
    setenv("GSM_SIM_REASON", why, 1);
    io_restore_terminal();
    execv("/proc/self/exe", device_argv);
    die("cannot restart");
}

static void on_power_lost(void)
{
    console_line("*** power lost during a flash write ***");
    sim_reboot("restarted after a power cut");
}

/* ---- uploads, as the configuration link would do them: in the background ---- */

static QueueHandle_t uploads;
static volatile bool uploading;

static bool same_on_device(uint8_t c, uint16_t id, uint32_t crc)
{
    static clip_reader_t r;
    clip_header_t h;
    return storage_check(&r, c, id, &h) == STORE_OK && h.crc32 == crc;
}

/* Runs one store operation; while clips are in use it waits and tries again. */
#define RETRY(st, expr) do { bool told_ = false; for (;;) { \
        storage_lock(UINT32_MAX); st = (expr); storage_unlock(); \
        if (st != STORE_IN_USE) break; \
        if (!told_) console_line("+UPLOAD: paused, clips are in use"); \
        told_ = true; vTaskDelay(pdMS_TO_TICKS(50)); } } while (0)

static store_status_t send_clip(int fd, const clip_header_t *h, uint8_t c, uint16_t id)
{
    static uint8_t buf[512];
    store_status_t st;
    RETRY(st, clip_put_begin(&store, c, id, h));
    while (st == STORE_OK) {
        const ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0) continue;                     /* interrupted by the tick */
        if (n == 0) break;
        RETRY(st, clip_put_write(&store, buf, (uint32_t)n));
    }
    if (st == STORE_OK) RETRY(st, clip_put_commit(&store));
    return st;
}

static void upload_task(void *arg)
{
    static char dir[160], path[512];
    (void)arg;
    for (;;) {
        unsigned sent = 0, same = 0, failed = 0;
        xQueueReceive(uploads, dir, portMAX_DELAY);
        for (uint8_t c = 0; c < CLIP_CATEGORIES && !failed; c++) {
            snprintf(path, sizeof path, "%s/audio/%s", dir, clip_category_names[c]);
            DIR *d = opendir(path);              /* the only malloc in any task, so it cannot deadlock */
            if (!d) continue;
            for (struct dirent *e; !failed && (e = readdir(d)); ) {
                char *end;
                clip_header_t h;
                const unsigned long id = strtoul(e->d_name, &end, 10);
                if (end == e->d_name || strcmp(end, ".ima") || id > 65535) continue;
                snprintf(path, sizeof path, "%s/audio/%s/%s", dir, clip_category_names[c], e->d_name);
                const int fd = open(path, O_RDONLY | O_CLOEXEC);
                if (fd < 0 || read(fd, &h, sizeof h) != (ssize_t)sizeof h) {
                    failed++;
                } else if (same_on_device(c, (uint16_t)id, h.crc32)) {
                    same++;
                } else {
                    const store_status_t st = send_clip(fd, &h, c, (uint16_t)id);
                    if (st == STORE_OK) { sent++; console_line("+UPLOAD: %s %lu stored, \"%s\"", clip_category_names[c], id, h.label); }
                    else { failed++; console_line("+UPLOAD: %s %lu %s", clip_category_names[c], id, st == STORE_FULL ? "does not fit" : "rejected"); }
                }
                if (fd >= 0) close(fd);
            }
            closedir(d);
        }
        console_line("+UPLOAD: done, %u sent, %u unchanged, %u failed", sent, same, failed);
        uploading = false;
    }
}

void sim_init(void)
{
    flash_sim_spend_time = spend_time;
    flash_sim_wait_ready = wait_ready;
    flash_sim_power_lost = on_power_lost;
    uploads = xQueueCreate(1, 160);
    if (!uploads) die("out of FreeRTOS heap");
    xTaskCreate(upload_task, "upload", 1024, NULL, 1, NULL);
}

/* ---- commands ---- */

static void cmd_corrupt(int argc, char **argv)
{
    static clip_reader_t r;
    uint8_t probe[64];
    const unsigned long id = argc == 4 ? strtoul(argv[3], NULL, 10) : 0;
    const int c = argc == 4 ? shell_category(argv[2]) : -1;
    if (c < 0 || id > 65535) { error("usage: sim corrupt area|zone|alarm NUMBER"); return; }
    storage_lock(UINT32_MAX);
    store_status_t st = store.mounted ? clip_open(&store, &r, (uint8_t)c, (uint16_t)id) : STORE_NO_FS;
    if (st == STORE_OK) {
        for (uint32_t skip = r.audio_bytes / 2; skip >= sizeof probe && st == STORE_OK; skip -= (uint32_t)sizeof probe)
            st = clip_read(&store, &r, probe, sizeof probe);
        clip_close(&store, &r);
    }
    bool done = false;
    const uint8_t *flash = flash_sim_mem + CLIP_PART_ADDR;
    const uint8_t *at = st == STORE_OK ? memmem(flash, CLIP_PART_SIZE, probe, sizeof probe) : NULL;
    if (at) { flash_sim_mem[CLIP_PART_ADDR + (size_t)(at - flash)] ^= 1; done = true; }
    storage_unlock();
    if (done) { console_line("flipped one bit in the audio of %s %lu", clip_category_names[c], id); ok(); } else error("cannot read that clip");
}

static void cmd_save(const char *path)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { error("cannot create the file"); return; }
    size_t done = 0;
    storage_lock(UINT32_MAX);                    /* no writes halfway through */
    while (done < CLIP_PART_SIZE) {
        const ssize_t n = write(fd, flash_sim_mem + CLIP_PART_ADDR + done, CLIP_PART_SIZE - done);
        if (n > 0) done += (size_t)n;
        else if (errno != EINTR) break;
    }
    storage_unlock();
    close(fd);
    if (done == CLIP_PART_SIZE) ok(); else error("cannot write the file");
}

const char *const sim_names[] = { "flash-busy", "timing", "corrupt", "sync", "power-cut", "reboot", "save", "wait",
                                  "exit", "help" };
const size_t sim_name_count = sizeof sim_names / sizeof *sim_names;

void sim_command(int argc, char **argv)
{
    const char *sub = argc > 1 ? argv[1] : "help", *arg = argc > 2 ? argv[2] : NULL;
    const unsigned long v = arg ? strtoul(arg, NULL, 10) : 0;

    if (!strcmp(sub, "flash-busy") && v && v <= 60000) {
        busy_until = (uptime_ms() + (uint32_t)v) | 1u;
        ok();
    } else if (!strcmp(sub, "timing") && arg && sim_set_timing(arg)) {
        ok();
    } else if (!strcmp(sub, "corrupt")) {
        cmd_corrupt(argc, argv);
    } else if (!strcmp(sub, "sync")) {
        if (!arg) arg = "library";
        char dir[160];
        if (uploading) { error("an upload is running"); return; }
        if (!store.mounted) { error("littlefs is not mounted"); return; }
        if (access(arg, R_OK | X_OK)) { error("no such folder on this computer"); return; }
        snprintf(dir, sizeof dir, "%s", arg);
        uploading = true;
        xQueueSend(uploads, dir, portMAX_DELAY);
        ok();
    } else if (!strcmp(sub, "power-cut")) {
        if (!arg) sim_reboot("restarted after a power cut");
        flash_sim_cut_power_after((long)v);
        console_line("power fails after %lu more flash writes or erases", v);
        ok();
    } else if (!strcmp(sub, "reboot")) {
        sim_reboot("restarted");
    } else if (!strcmp(sub, "save") && arg) {
        cmd_save(arg);
    } else if (!strcmp(sub, "wait")) {           /* for scripts */
        if (v) vTaskDelay(pdMS_TO_TICKS((uint32_t)v));
        else while (call_status().active || uploading || !strcmp(call_status().state, "starting module")) vTaskDelay(pdMS_TO_TICKS(20));
        ok();
    } else if (!strcmp(sub, "exit")) {
        device_exit(0);
    } else if (!strcmp(sub, "help")) {
        console_line("  sim flash-busy MS            flash cannot be read for a while");
        console_line("  sim timing typical|worst|off flash speed");
        console_line("  sim corrupt zone 2           flip one bit in a clip");
        console_line("  sim sync [FOLDER]            upload new or changed clips, in the background (library)");
        console_line("  sim power-cut [N]            cut the power now, or during flash write N from now");
        console_line("  sim reboot                   restart; the flash keeps its contents");
        console_line("  sim save FILE                write the littlefs partition to a file");
        console_line("  sim wait [MS]                wait, or until the call and upload are over");
        console_line("  sim exit                     stop the simulator");
        ok();
    } else {
        error("see 'sim help'");
    }
}
