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
static SemaphoreHandle_t mutex;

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
    if (!mutex) die("out of FreeRTOS heap");
    (void)clip_store_mount(&store);
}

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
