/* Decoder task and USB task. */
#include "device.h"
#include <string.h>

typedef enum { CMD_PREPARE, CMD_STOP } cmd_type_t;
typedef struct { cmd_type_t type; uint32_t call; uint16_t ids[PLAYER_CLIPS]; TaskHandle_t notify; } cmd_t;

player_config_t audio_config = { .lead_in_ms = 1000, .repeat_gap_ms = 1500, .repeats = 2 };

static player_t player;
static SemaphoreHandle_t player_mutex;           /* player_start/stop against the USB task */
static QueueHandle_t commands;
static volatile bool streaming;
static volatile uint32_t current_call, lowest_buffer_ms;
volatile bool audio_pace_timer;
static volatile pcm_stats_t pcm;

void player_lock(void) { taskENTER_CRITICAL(); }
void player_unlock(void) { taskEXIT_CRITICAL(); }

/* Which of the opened clips are not the ones in the manifest: an update is unfinished. */
static uint8_t outdated_clips(const uint16_t ids[PLAYER_CLIPS])
{
    static manifest_reader_t m;
    manifest_entry_t entry;
    uint8_t bits = 0;
    if (player.clip_count == 0 || manifest_open(&store, &m) != STORE_OK) return 0;
    for (uint8_t i = 0; i < player.clip_count; i++) {
        const uint8_t c = player.clip_category[i];
        if (manifest_find(&store, &m, c, ids[c], &entry) != STORE_OK || entry.crc32 != player.clip[i].hdr.crc32)
            bits |= (uint8_t)(1u << c);
    }
    manifest_close(&store, &m);
    return bits;
}

static void prepare(const cmd_t *c)
{
    event_t e = { .type = EV_PREPARED, .call = c->call };
    storage_lock(UINT32_MAX);
    xSemaphoreTake(player_mutex, portMAX_DELAY);
    player_start(&player, store.mounted ? &store : NULL, c->ids, &audio_config);
    current_call = c->call;
    lowest_buffer_ms = UINT32_MAX;
    xSemaphoreGive(player_mutex);
    e.outdated = outdated_clips(c->ids);
    player_service(&player);                     /* prefill while the phone still rings */
    storage_unlock();
    e.missing = player.missing_clips;
    for (uint8_t i = 0; i < player.clip_count; i++) memcpy(e.labels[i], player.clip[i].hdr.label, CLIP_LABEL_SIZE);
    call_post(&e);
}

static void decoder_task(void *arg)
{
    bool active = false;
    cmd_t c;
    (void)arg;
    for (;;) {
        if (xQueueReceive(commands, &c, active ? pdMS_TO_TICKS(5) : portMAX_DELAY)) {
            if (c.type == CMD_PREPARE) {
                prepare(&c);
                active = true;
            } else {
                storage_lock(UINT32_MAX);
                xSemaphoreTake(player_mutex, portMAX_DELAY);
                player_stop(&player);
                xSemaphoreGive(player_mutex);
                storage_unlock();
                active = false;
                xTaskNotifyGive(c.notify);
            }
            continue;
        }
        /* Decode first, so the PCM ring is full before waiting for the clip store. The wait is short
         * but not zero: only polling for the mutex starves when another task keeps taking it, while
         * waiting puts this task next in line. */
        bool more;
        do {
            more = player_decode(&player);
            if (storage_lock(20)) {
                more |= player_read_ahead(&player);
                storage_unlock();
            }
        } while (more);
    }
}

static void usb_task(void *arg)
{
    static uint8_t rx[2048], tx[2048];
    size_t owed = 0;
    uint32_t last_rx = 0, started = 0, paid = 0;
    bool was_streaming = false, reported = false;
    (void)arg;
    for (;;) {
        /* Always drain incoming audio. It also sets the pace: one byte out for each byte in. */
        const size_t n = xStreamBufferReceive(pcm_rx, rx, sizeof rx, pdMS_TO_TICKS(20));
        if (!streaming) { was_streaming = false; continue; }
        if (!was_streaming) { was_streaming = true; reported = false; owed = paid = 0; started = last_rx = uptime_ms(); pcm = (pcm_stats_t){ 0, 0, 0, 0 }; }
        const uint32_t now = uptime_ms();
        if (n) {
            if (pcm.bytes_in && now - last_rx > pcm.longest_gap_ms) pcm.longest_gap_ms = now - last_rx;
            pcm.bytes_in += (uint32_t)n;
            last_rx = now;
        } else if (!reported && !audio_pace_timer && uptime_ms() - last_rx > 2000u) {
            reported = true;
            call_post(&(event_t){ .type = EV_PCM_LOST, .call = current_call });
        }
        pcm.ms = now - started;
        if (audio_pace_timer) { owed += pcm.ms * 32u - paid; paid = pcm.ms * 32u; }
        else owed += n;
        const size_t len = (owed < sizeof tx ? owed : sizeof tx) & ~(size_t)1;       /* whole samples */
        if (len == 0) continue;

        xSemaphoreTake(player_mutex, portMAX_DELAY);
        const bool still = streaming;            /* may have been stopped while waiting */
        bool finished = false;
        if (still) {
            player_pull(&player, tx, len);
            finished = player_finished(&player);
            const uint32_t ms = player_buffered_ms(&player);
            if (player.seg != SEG_DONE && ms < lowest_buffer_ms) lowest_buffer_ms = ms;
        }
        xSemaphoreGive(player_mutex);
        if (!still) continue;
        owed -= len;
        if (pcm_write(tx, len)) pcm.bytes_out += (uint32_t)len;
        if (finished && !reported) {             /* silence keeps flowing until the call task stops it */
            reported = true;
            call_post(&(event_t){ .type = EV_PLAYED, .call = current_call });
        }
    }
}

pcm_stats_t audio_pcm_stats(void)
{
    return (pcm_stats_t){ pcm.bytes_in, pcm.bytes_out, pcm.ms, pcm.longest_gap_ms };
}

void audio_init(void)
{
    commands = xQueueCreate(4, sizeof(cmd_t));
    player_mutex = xSemaphoreCreateMutex();
    if (!commands || !player_mutex) die("out of FreeRTOS heap");
    xTaskCreate(decoder_task, "decoder", 1024, NULL, 4, NULL);
    xTaskCreate(usb_task, "usb", 512, NULL, 5, NULL);
}

void audio_prepare(uint32_t call, const uint16_t ids[PLAYER_CLIPS])
{
    cmd_t c = { .type = CMD_PREPARE, .call = call };
    memcpy(c.ids, ids, sizeof c.ids);
    xQueueSend(commands, &c, portMAX_DELAY);
}

void audio_stream(bool on) { streaming = on; }

void audio_stop(void)
{
    cmd_t c = { .type = CMD_STOP, .notify = xTaskGetCurrentTaskHandle() };
    streaming = false;
    xQueueSend(commands, &c, portMAX_DELAY);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);     /* the clips are closed when this returns */
}

audio_stats_t audio_stats(void)
{
    return (audio_stats_t){ .underrun_ms = player.underrun_bytes / 32u, .missing = player.missing_clips,
                            .buffered_ms = player_buffered_ms(&player), .read_failed = player.read_failed,
                            .lowest_buffer_ms = lowest_buffer_ms == UINT32_MAX ? 0 : lowest_buffer_ms };
}
