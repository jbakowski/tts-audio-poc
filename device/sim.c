/* Simulator-only commands: faults, time, uploads from a host folder, reboot. */
#define _GNU_SOURCE
#include "device.h"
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
static volatile bool uploading, checking = true;

/* Runs one store operation; while clips are in use it waits and tries again. */
#define RETRY(st, expr) do { bool told_ = false; for (;;) { \
        storage_lock(UINT32_MAX); st = (expr); storage_unlock(); \
        if (st != STORE_IN_USE) break; \
        if (!told_) console_line("+UPLOAD: paused, clips are in use"); \
        told_ = true; vTaskDelay(pdMS_TO_TICKS(50)); } } while (0)

static bool host_read(int fd, void *buf, size_t len, off_t at)
{
    for (size_t done = 0; done < len; ) {
        const ssize_t n = pread(fd, (char *)buf + done, len - done, at + (off_t)done);
        if (n > 0) done += (size_t)n;
        else if (n == 0 || errno != EINTR) return false;     /* EINTR: the tick */
    }
    return true;
}

/* The rest of a file, after its header, into the file that has been begun. */
static store_status_t send_rest(int fd, off_t at, uint32_t left)
{
    static uint8_t buf[512];
    store_status_t st = STORE_OK;
    for (; left && st == STORE_OK; ) {
        const uint32_t n = left < sizeof buf ? left : (uint32_t)sizeof buf;
        if (!host_read(fd, buf, n, at)) st = STORE_BAD;
        else RETRY(st, clip_put_write(&store, buf, n));
        at += (off_t)n;
        left -= n;
    }
    if (st == STORE_OK) RETRY(st, clip_put_commit(&store));
    else { storage_lock(UINT32_MAX); clip_put_abort(&store); storage_unlock(); }
    return st;
}

static store_status_t send_clip(const char *dir, const manifest_entry_t *e)
{
    static char path[256];
    clip_header_t h;
    store_status_t st = STORE_BAD;
    snprintf(path, sizeof path, "%s/audio/%s/%03u.ima", dir, clip_category_names[e->category], e->id);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && host_read(fd, &h, sizeof h, 0) && h.crc32 == e->crc32 && e->size > sizeof h) {
        RETRY(st, clip_put_begin(&store, e->category, e->id, &h));
        if (st == STORE_OK) st = send_rest(fd, sizeof h, e->size - (uint32_t)sizeof h);
    }
    if (fd >= 0) close(fd);
    if (st == STORE_OK) console_line("+UPLOAD: %s %u stored, \"%s\"", clip_category_names[e->category], e->id, h.label);
    else if (st != STORE_FULL) console_line("+UPLOAD: %s %u rejected", clip_category_names[e->category], e->id);
    return st;
}

static manifest_reader_t manifest;

static store_status_t send_manifest(int fd, const manifest_header_t *h)
{
    store_status_t st;
    storage_lock(UINT32_MAX);
    st = manifest_open(&store, &manifest);
    const bool same = st == STORE_OK && manifest.hdr.crc32 == h->crc32;
    manifest_close(&store, &manifest);
    storage_unlock();
    if (same) return STORE_OK;
    RETRY(st, manifest_put_begin(&store, h));
    if (st == STORE_OK) st = send_rest(fd, sizeof *h, h->count * (uint32_t)sizeof(manifest_entry_t));
    if (st == STORE_OK) console_line("+UPLOAD: new set %08x, %u clips", (unsigned)h->crc32, h->count);
    return st;
}

/* Before anything is sent, to make room. */
static unsigned remove_extra_clips(void)
{
    static clip_walk_t walk;
    manifest_entry_t e;
    unsigned removed = 0;
    uint16_t id;
    memset(&walk, 0, sizeof walk);
    for (;;) {
        storage_lock(UINT32_MAX);
        store_status_t st = clip_walk(&store, &walk, &id);
        const bool extra = st == STORE_OK && manifest_find(&store, &manifest, walk.category, id, &e) == STORE_NOT_FOUND;
        storage_unlock();
        if (st != STORE_OK) break;
        if (!extra) continue;
        RETRY(st, clip_remove(&store, walk.category, id));
        if (st == STORE_OK) { removed++; console_line("+UPLOAD: %s %u removed", clip_category_names[walk.category], id); }
    }
    storage_lock(UINT32_MAX);
    clip_walk_end(&store, &walk);
    storage_unlock();
    return removed;
}

/* Sends every clip the device asks for. On a nearly full partition a clip may only fit once others
 * have been replaced by shorter ones, so this repeats as long as it helps. */
static bool send_clips(const char *dir, bool full, unsigned *sent)
{
    static clip_reader_t r;
    for (;;) {
        unsigned stored = 0, no_room = 0;
        bool failed = false;
        for (uint16_t i = 0; i < manifest.hdr.count; i++) {
            manifest_entry_t e;
            storage_lock(UINT32_MAX);
            store_status_t st = manifest_entry(&store, &manifest, i, &e);
            storage_unlock();
            if (st != STORE_OK) return false;
            if (storage_clip_state(&r, &e, full) == CLIP_CURRENT) continue;
            st = send_clip(dir, &e);
            if (st == STORE_OK) stored++;
            else if (st == STORE_FULL) no_room++;
            else failed = true;
        }
        *sent += stored;
        if (failed) return false;
        if (no_room == 0) return true;
        if (stored == 0) { console_line("+UPLOAD: %u clips do not fit", no_room); return false; }
    }
}

/* The app's side of an update and the device's, in one task. The app only needs the manifest and
 * the clip files; what to send follows from what the device reports. */
static void update(const char *dir)
{
    static char path[256];
    manifest_header_t h;
    unsigned sent = 0;

    snprintf(path, sizeof path, "%s/%s", dir, MANIFEST_PATH);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || !host_read(fd, &h, sizeof h, 0)) {
        console_line("+UPLOAD: failed, no manifest in %s (tools/pack.py writes one)", dir);
        if (fd >= 0) close(fd);
        return;
    }
    store_status_t st = send_manifest(fd, &h);
    close(fd);
    if (st == STORE_OK) {
        storage_lock(UINT32_MAX);
        st = manifest_open(&store, &manifest);
        storage_unlock();
    }
    if (st != STORE_OK) {
        console_line("+UPLOAD: failed, %s; nothing was changed", st == STORE_FULL ? "the set does not fit" : "the manifest is rejected");
        return;
    }
    const unsigned removed = remove_extra_clips(), clips = manifest.hdr.count;
    bool good = send_clips(dir, false, &sent);               /* what is missing or has changed: quick to find */
    if (good) {
        console_line("+UPLOAD: every clip is in place, checking the audio");
        good = send_clips(dir, true, &sent);                 /* and what has been damaged since */
    }
    storage_lock(UINT32_MAX);
    manifest_close(&store, &manifest);
    storage_unlock();
    console_line("+UPLOAD: %s, %u sent, %u unchanged, %u removed", good ? "done" : "INCOMPLETE", sent,
                 sent < clips ? clips - sent : 0, removed);
}

static void upload_task(void *arg)
{
    static char dir[160];
    (void)arg;
    storage_set_report();
    checking = false;
    for (;;) {
        xQueueReceive(uploads, dir, portMAX_DELAY);
        update(dir);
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
        else while (call_status().active || uploading || checking || !strcmp(call_status().state, "starting module")) vTaskDelay(pdMS_TO_TICKS(20));
        ok();
    } else if (!strcmp(sub, "exit")) {
        device_exit(0);
    } else if (!strcmp(sub, "help")) {
        console_line("  sim flash-busy MS            flash cannot be read for a while");
        console_line("  sim timing typical|worst|off flash speed");
        console_line("  sim corrupt zone 2           flip one bit in a clip");
        console_line("  sim sync [FOLDER]            update to the clips in a folder, in the background (library)");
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
