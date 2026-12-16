/* Boots from a littlefs image and guards the clip store with a mutex. */
#define _GNU_SOURCE
#include "device.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "crc32.h"
#include "flash_sim.h"

clip_store_t store;
static SemaphoreHandle_t mutex, check_mutex;

bool storage_lock(uint32_t timeout_ms)
{
    return xSemaphoreTake(mutex, timeout_ms == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void storage_unlock(void) { xSemaphoreGive(mutex); }

/* The flash chip lives in shared memory, so it keeps its contents across a simulated reboot. */
void storage_init(const char *image_path)
{
    const char *inherited = getenv("GSM_SIM_FLASH");
    int fd = inherited ? atoi(inherited) : memfd_create("nor-flash", 0);
    if (fd < 0 || (!inherited && ftruncate(fd, FLASH_SIM_SIZE))) die("cannot create the simulated flash");
    flash_sim_mem = mmap(NULL, FLASH_SIM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (flash_sim_mem == MAP_FAILED) die("cannot map the simulated flash");

    if (!inherited) {
        char num[12];
        snprintf(num, sizeof num, "%d", fd);
        setenv("GSM_SIM_FLASH", num, 1);
        flash_sim_init();
        int img = open(image_path, O_RDONLY);
        if (img < 0) die("cannot open the littlefs image");
        ssize_t n;
        size_t size = 0;
        while (size < CLIP_PART_SIZE &&
               (n = read(img, flash_sim_mem + CLIP_PART_ADDR + size, CLIP_PART_SIZE - size)) > 0)
            size += (size_t)n;
        char extra;
        if (size == 0 || read(img, &extra, 1) > 0) die("the littlefs image is empty or larger than 15 MB");
        close(img);
    }
    mutex = xSemaphoreCreateMutex();
    check_mutex = xSemaphoreCreateMutex();
    if (!mutex || !check_mutex) die("out of FreeRTOS heap");
    (void)clip_store_mount(&store);
}

clip_state_t storage_clip_state(clip_reader_t *r, const manifest_entry_t *e, bool full)
{
    clip_header_t h;
    storage_lock(UINT32_MAX);
    const clip_state_t state = clip_state(&store, r, e);
    storage_unlock();
    if (state != CLIP_CURRENT || !full) return state;
    return storage_check(r, e->category, e->id, &h) == STORE_OK ? CLIP_CURRENT : CLIP_DAMAGED;
}

static void show_clip(uint8_t category, uint16_t id, const char *what)
{
    console_line("%-5s %3u  %s", clip_category_names[category], id, what);
}

static store_status_t check_set(bool full, bool show, set_report_t *out)
{
    static manifest_reader_t m;
    static clip_reader_t r;
    static clip_walk_t walk;
    manifest_entry_t e;
    uint16_t id;

    memset(out, 0, sizeof *out);
    storage_lock(UINT32_MAX);
    store_status_t st = manifest_open(&store, &m);
    storage_unlock();
    if (st != STORE_OK) return st;
    out->set = m.hdr.crc32;
    out->clips = m.hdr.count;
    for (uint16_t i = 0; i < m.hdr.count && st == STORE_OK; i++) {
        storage_lock(UINT32_MAX);
        st = manifest_entry(&store, &m, i, &e);
        storage_unlock();
        if (st != STORE_OK) break;
        const clip_state_t state = storage_clip_state(&r, &e, full);
        if (state == CLIP_CURRENT) continue;
        *(state == CLIP_MISSING ? &out->missing : state == CLIP_DAMAGED ? &out->damaged : &out->other) += 1;
        if (show) show_clip(e.category, e.id, clip_state_names[state]);
    }
    memset(&walk, 0, sizeof walk);
    while (st == STORE_OK) {
        storage_lock(UINT32_MAX);
        st = clip_walk(&store, &walk, &id);
        const bool extra = st == STORE_OK && manifest_find(&store, &m, walk.category, id, &e) == STORE_NOT_FOUND;
        storage_unlock();
        if (!extra) continue;
        out->extra++;
        if (show) show_clip(walk.category, id, "not in the set");
    }
    storage_lock(UINT32_MAX);
    clip_walk_end(&store, &walk);
    manifest_close(&store, &m);
    storage_unlock();
    return st == STORE_NOT_FOUND ? STORE_OK : st;            /* the walk ended normally */
}

store_status_t storage_check_set(bool full, bool show, set_report_t *out)
{
    xSemaphoreTake(check_mutex, portMAX_DELAY);
    const store_status_t st = check_set(full, show, out);
    xSemaphoreGive(check_mutex);
    return st;
}

bool set_complete(const set_report_t *r) { return !(r->missing | r->other | r->damaged | r->extra); }

void storage_boot_report(void)
{
    const char *reason = getenv("GSM_SIM_REASON");
    console_line("[boot] %s", reason ? reason : "power on");
    if (!store.mounted) {
        console_line("[boot] littlefs does not mount: calls will play the fallback tone");
        return;
    }
    uint32_t used = 0;
    (void)clip_store_used_blocks(&store, &used);             /* no tasks yet, so no lock */
    console_line("[boot] littlefs mounted, %u of %u blocks used", (unsigned)used,
                 (unsigned)(CLIP_PART_SIZE / FLASH_SECTOR_SIZE));
}

/* Opening every clip takes a while, so this runs in the background after the start. */
void storage_set_report(void)
{
    set_report_t r;
    if (!store.mounted) return;
    const store_status_t st = storage_check_set(false, false, &r);
    if (st != STORE_OK) console_line("[boot] %s", st == STORE_NOT_FOUND ? "no manifest" : "the manifest is damaged");
    else if (set_complete(&r)) console_line("[boot] set %08x, %u clips, complete", (unsigned)r.set, r.clips);
    else console_line("[boot] set %08x INCOMPLETE: %u of %u clips to go, %u to remove", (unsigned)r.set,
                      r.missing + r.other + r.damaged, r.clips, r.extra);
}

store_status_t storage_check(clip_reader_t *r, uint8_t category, uint16_t id, clip_header_t *h)
{
    uint8_t buf[512];

    storage_lock(UINT32_MAX);
    store_status_t st = clip_open(&store, r, category, id);
    storage_unlock();
    if (st != STORE_OK) return st;
    *h = r->hdr;
    uint32_t crc = crc32_update(0, h, offsetof(clip_header_t, crc32));
    for (uint32_t left = r->audio_bytes; left && st == STORE_OK; ) {
        const uint32_t n = left < sizeof buf ? left : (uint32_t)sizeof buf;
        storage_lock(UINT32_MAX);
        st = clip_read(&store, r, buf, n);
        storage_unlock();
        crc = crc32_update(crc, buf, n);
        left -= n;
    }
    storage_lock(UINT32_MAX);
    clip_close(&store, r);
    storage_unlock();
    return st == STORE_OK && crc != h->crc32 ? STORE_BAD : st;
}
