/* Call control. One AT command is in flight at a time; a hang-up during one waits for its answer. */
#include "device.h"
#include <stdio.h>
#include <string.h>

typedef enum {
    ST_NO_MODULE, ST_INIT_AT, ST_INIT_HANGUP, ST_INIT_FORMAT, ST_IDLE,
    ST_DIALLING, ST_RINGING, ST_STARTING, ST_PLAYING, ST_DRAINING, ST_STOPPING, ST_HANGING_UP
} state_t;
static const char *const names[] = {
    "no module", "starting module", "starting module", "starting module", "idle",
    "dialling", "ringing", "answered", "playing", "playing", "ending", "ending" };

uint32_t call_ring_timeout_ms = 60000;

static QueueHandle_t events;
static TaskHandle_t call_handle;
static volatile state_t state = ST_NO_MODULE;
static volatile uint32_t state_since, deadline;  /* deadline 0: none */
static uint32_t number_of_call, played;
static event_t call;                             /* the request being served */
static bool active, prepared, answered, want_end, remote_ended;
static const char *reason;

static void enter(state_t s, uint32_t timeout_ms)
{
    state = s;
    state_since = uptime_ms();
    deadline = timeout_ms ? (state_since + timeout_ms) | 1u : 0;
}

static void send(const char *cmd, state_t next)
{
    char line[40];
    snprintf(line, sizeof line, "%s\r", cmd);
    (void)at_write(line);
    enter(next, 5000);
}

static void finish(state_t next)
{
    if (active) {
        audio_stop();
        const audio_stats_t a = audio_stats();
        console_line("+CALL: ended, %s", reason);
        if (a.underrun_ms) console_line("+CALL: %u ms of dropouts", (unsigned)a.underrun_ms);
        if (a.read_failed) console_line("+CALL: message cut short by a flash read error");
        active = false;
    }
    enter(next, 0);
}

static void module_silent(void)
{
    console_line("[module] not responding");
    reason = "module not responding";
    finish(ST_NO_MODULE);
    module_close();                              /* the modem task opens it again */
}

static void maybe_start(void)
{
    if (state == ST_RINGING && answered && prepared) send("AT+CPCMREG=1", ST_STARTING);
}

static void say_labels(void)
{
    char text[PLAYER_CLIPS * (CLIP_LABEL_SIZE + 2)];
    size_t n = 0;
    for (size_t i = 0; i < PLAYER_CLIPS; i++)
        if (call.labels[i][0]) n += (size_t)snprintf(text + n, sizeof text - n, "%s%s", n ? ". " : "", call.labels[i]);
    if (n) console_line("+CALL: \"%s\"", text);
}

static void stop_audio_path(void)
{
    audio_stream(false);
    send("AT+CPCMREG=0", ST_STOPPING);
}

static void on_request(const event_t *e)
{
    call_reply_t r = REPLY_OK;
    if (e->type == EV_START) {
        if (state < ST_IDLE) r = REPLY_NO_MODULE;
        else if (state != ST_IDLE) r = REPLY_BUSY;
    } else if (!active) {
        r = REPLY_NO_CALL;
    }
    xTaskNotify(e->reply_to, r, eSetValueWithOverwrite);
    if (r != REPLY_OK) return;

    if (e->type == EV_START) {
        char cmd[32];
        call = *e;
        active = true;
        prepared = answered = want_end = remote_ended = false;
        reason = "finished";
        number_of_call++;
        console_line("+CALL: dialling %s", call.number);
        audio_prepare(number_of_call, call.ids); /* dial and read the clips at the same time */
        snprintf(cmd, sizeof cmd, "ATD%s;", call.number);
        send(cmd, ST_DIALLING);
        return;
    }
    if (!want_end && state != ST_DRAINING && state != ST_STOPPING && state != ST_HANGING_UP) reason = "hung up by device";
    switch (state) {
    case ST_DIALLING: case ST_STARTING: want_end = true; break;
    case ST_RINGING: send("AT+CHUP", ST_HANGING_UP); break;
    case ST_PLAYING: stop_audio_path(); break;
    default: break;                              /* already ending */
    }
}

static void on_ok(bool ok)
{
    switch (state) {
    case ST_INIT_AT:     if (ok) send("AT+CHUP", ST_INIT_HANGUP); else module_silent(); break;
    case ST_INIT_HANGUP: send("AT+CPCMFRM=1", ST_INIT_FORMAT); break;       /* ended a call from before a reboot */
    case ST_INIT_FORMAT:
        if (!ok) { console_line("[module] refuses 16 kHz audio"); module_silent(); break; }
        console_line("[module] ready");
        enter(ST_IDLE, 0);
        break;
    case ST_DIALLING:
        if (!ok) { reason = "module refused to dial"; finish(ST_IDLE); }
        else if (remote_ended) finish(ST_IDLE);
        else if (want_end) send("AT+CHUP", ST_HANGING_UP);
        else { console_line("+CALL: ringing"); enter(ST_RINGING, call_ring_timeout_ms); }
        break;
    case ST_STARTING:
        if (!ok) { reason = "module refused audio"; send("AT+CHUP", ST_HANGING_UP); }
        else if (want_end || remote_ended) stop_audio_path();
        else {
            console_line("+CALL: playing area %u, zone %u, alarm %u", call.ids[0], call.ids[1], call.ids[2]);
            say_labels();
            enter(ST_PLAYING, 0);
            audio_stream(true);
        }
        break;
    case ST_STOPPING:
        if (remote_ended) finish(ST_IDLE); else send("AT+CHUP", ST_HANGING_UP);
        break;
    case ST_HANGING_UP: finish(ST_IDLE); break;
    default: break;
    }
}

static void on_remote_end(const char *why)
{
    if (!active || state == ST_HANGING_UP) return;           /* our own hang-up is reported too */
    if (!remote_ended && !want_end && state != ST_DRAINING && state != ST_STOPPING) reason = why;
    remote_ended = true;
    if (state == ST_RINGING) finish(ST_IDLE);
    else if (state == ST_PLAYING || state == ST_DRAINING) stop_audio_path();
}

static void on_timeout(void)
{
    switch (state) {
    case ST_RINGING:  reason = "no answer"; send("AT+CHUP", ST_HANGING_UP); break;
    case ST_DRAINING: stop_audio_path(); break;
    case ST_IDLE: case ST_NO_MODULE: case ST_PLAYING: deadline = 0; break;
    default:          audio_stream(false); module_silent(); break;
    }
}

static void call_task(void *arg)
{
    event_t e;
    (void)arg;
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        if (deadline) {
            const int32_t left = (int32_t)(deadline - uptime_ms());
            if (left <= 0) { on_timeout(); continue; }
            wait = pdMS_TO_TICKS((uint32_t)left < 100u ? (uint32_t)left : 100u);
        }
        if (!xQueueReceive(events, &e, wait)) continue;
        switch (e.type) {
        case EV_START: case EV_HANGUP: on_request(&e); break;
        case EV_MODULE_UP:   send("AT", ST_INIT_AT); break;
        case EV_MODULE_DOWN:
            if (state == ST_NO_MODULE) break;
            audio_stream(false);
            console_line("[module] disconnected");
            reason = "module disconnected";
            finish(ST_NO_MODULE);
            break;
        case EV_PREPARED:
            if (!active || e.call != number_of_call) break;
            prepared = true;
            memcpy(call.labels, e.labels, sizeof call.labels);
            if (!store.mounted) console_line("+CALL: no clips available, using the fallback tone");
            else if (e.missing) console_line("+CALL: %u clip(s) missing or damaged, %s", (unsigned)e.missing,
                                             e.missing == PLAYER_CLIPS ? "using the fallback tone" : "skipped");
            for (uint8_t i = 0; i < PLAYER_CLIPS; i++)
                if (e.outdated & (1u << i)) console_line("+CALL: %s %u is not the version in the manifest, playing it anyway",
                                                         clip_category_names[i], call.ids[i]);
            maybe_start();
            break;
        case EV_ANSWERED:
            if (state != ST_RINGING || answered) break;
            answered = true;
            console_line("+CALL: answered");
            maybe_start();
            break;
        case EV_PLAYED:
            if (state != ST_PLAYING || e.call != number_of_call) break;
            played++;
            enter(ST_DRAINING, 300);             /* let the module play what it has buffered */
            break;
        case EV_PCM_LOST:
            if (state != ST_PLAYING || e.call != number_of_call) break;
            reason = "no audio from the module";
            stop_audio_path();
            break;
        case EV_AT_OK:      on_ok(true); break;
        case EV_AT_ERROR:   on_ok(false); break;
        case EV_REMOTE_END: on_remote_end(answered ? "hung up by the other side" : "declined"); break;
        case EV_BUSY:       on_remote_end("declined"); break;
        }
    }
}

/* Owns the module's ports: finds the module, splits its answers into lines. */
static void modem_task(void *arg)
{
    static const struct { const char *text; event_type_t type; } known[] = {
        { "OK", EV_AT_OK }, { "ERROR", EV_AT_ERROR }, { "VOICE CALL: BEGIN", EV_ANSWERED },
        { "VOICE CALL: END", EV_REMOTE_END }, { "NO CARRIER", EV_REMOTE_END }, { "BUSY", EV_BUSY } };
    char line[80];
    size_t len = 0;
    bool open = false, told = false;
    (void)arg;
    for (;;) {
        if (open && (module_lost() || state == ST_NO_MODULE)) {
            if (module_lost()) call_post(&(event_t){ .type = EV_MODULE_DOWN });
            module_close();
            open = false;
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (!open) {
            if (!module_open()) {
                if (!told) console_line("[module] not connected, waiting (start tools/phone.py)");
                told = true;
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            open = true;
            told = false;
            len = 0;
            state = ST_INIT_AT;
            call_post(&(event_t){ .type = EV_MODULE_UP });
        }
        char c;
        if (!xStreamBufferReceive(at_rx, &c, 1, pdMS_TO_TICKS(50))) continue;
        if (c != '\r' && c != '\n') {
            if (len < sizeof line - 1) line[len++] = c;
            continue;
        }
        line[len] = 0;
        for (size_t i = 0; len && i < sizeof known / sizeof *known; i++)
            if (!strncmp(line, known[i].text, strlen(known[i].text))) {
                call_post(&(event_t){ .type = known[i].type });
                break;
            }
        len = 0;
    }
}

void call_init(void)
{
    events = xQueueCreate(16, sizeof(event_t));
    if (!events) die("out of FreeRTOS heap");
    xTaskCreate(call_task, "call", 1024, NULL, 3, &call_handle);
    xTaskCreate(modem_task, "modem", 512, NULL, 3, NULL);
}

void call_post(const event_t *e) { xQueueSend(events, e, portMAX_DELAY); }

call_reply_t call_request(event_t *e)
{
    uint32_t r = 0;
    e->reply_to = xTaskGetCurrentTaskHandle();
    call_post(e);
    xTaskNotifyWait(0, 0, &r, portMAX_DELAY);
    return (call_reply_t)r;
}

call_status_t call_status(void)
{
    taskENTER_CRITICAL();
    call_status_t s = { .state = names[state], .active = active, .playing = state == ST_PLAYING || state == ST_DRAINING,
                        .state_ms = uptime_ms() - state_since, .made = number_of_call, .played = played };
    memcpy(s.ids, call.ids, sizeof s.ids);
    memcpy(s.number, call.number, sizeof s.number);
    taskEXIT_CRITICAL();
    return s;
}
