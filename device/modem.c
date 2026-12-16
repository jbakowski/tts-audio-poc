/* The cellular module: finds it, unlocks the SIM, waits for the network and splits its answers into
 * lines. Call control (call.c) only starts once all of that is done.
 *
 * A wrong PIN costs one of three tries, and a SIM without tries left needs its PUK. So the PIN from
 * the settings is only sent by itself when all tries are left; after that, only a typed one is. */
#define _GNU_SOURCE
#include "device.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

modem_config_t modem_config = {
    .at_path = "/tmp/gsm_at", .pcm_path = "/tmp/gsm_pcm", .number = "+48000000000",
    .audio_format = "AT+CPCMFRM=1", .audio_start = "AT+CPCMREG=1", .audio_stop = "AT+CPCMREG=0" };
modem_info_t modem_info = { .state = "no module", .tries = -1 };
volatile bool modem_log_console, modem_show_answers;

static volatile bool restart, wants_pin;
static QueueHandle_t typed_pin;
static int log_fd = -1;

/* ---- settings file ---- */

void modem_load_config(const char *path)
{
    static const struct { const char *key; size_t at, size; } fields[] = {
#define FIELD(name, key) { key, offsetof(modem_config_t, name), sizeof modem_config.name }
        FIELD(at_path, "at"), FIELD(pcm_path, "pcm"), FIELD(pin, "pin"), FIELD(number, "number"), FIELD(log_path, "log"),
        FIELD(audio_format, "audio_format"), FIELD(audio_start, "audio_start"), FIELD(audio_stop, "audio_stop") };
    char line[256], problem[160];
    struct stat st;
    FILE *f = fopen(path, "r");
    if (!f) die("cannot open the module settings; copy module.conf.example to module.conf");
    modem_config.at_path[0] = modem_config.pcm_path[0] = modem_config.number[0] = 0;
    for (int n = 1; fgets(line, sizeof line, f); n++) {
        char *hash = line;
        while ((hash = strchr(hash, '#')) && hash != line && hash[-1] != ' ' && hash[-1] != '\t') hash++;
        if (hash) *hash = 0;
        char *value = strchr(line, '='), *key = line + strspn(line, " \t");
        size_t len = strcspn(key, " \t=\r\n");
        if (!*key || *key == '\r' || *key == '\n') continue;
        snprintf(problem, sizeof problem, "%s, line %d: not understood", path, n);      /* never shows the line: it may hold the PIN */
        if (!value) die(problem);
        key[len] = 0;
        value += 1 + strspn(value + 1, " \t");
        size_t vlen = strlen(value);
        while (vlen && strchr(" \t\r\n", value[vlen - 1])) value[--vlen] = 0;
        if (!strcmp(key, "pace")) {
            if (strcmp(value, "timer") && strcmp(value, "module")) die(problem);
            audio_pace_timer = !strcmp(value, "timer");
            continue;
        }
        size_t i = 0;
        while (i < sizeof fields / sizeof *fields && strcmp(key, fields[i].key)) i++;
        if (i == sizeof fields / sizeof *fields || vlen >= fields[i].size) die(problem);
        strcpy((char *)&modem_config + fields[i].at, value);
    }
    if (!modem_config.at_path[0] || !modem_config.pcm_path[0]) die("the module settings need both 'at' and 'pcm'; run 'make module-check' to find the ports");
    if (modem_config.pin[0] && !modem_pin_valid(modem_config.pin)) die("the PIN in the module settings must be 4 to 8 digits");
    if (modem_config.pin[0] && fstat(fileno(f), &st) == 0 && (st.st_mode & 077))
        fprintf(stderr, "warning: other users can read the PIN in %s; run: chmod 600 %s\n", path, path);
    fclose(f);
}

bool modem_pin_valid(const char *pin)
{
    const size_t n = strspn(pin, "0123456789");
    return n >= 4 && n <= 8 && !pin[n];
}

/* ---- AT traffic ---- */

/* PINs never reach the screen or the log, also not when the module echoes the command. */
static const char *masked(const char *line, char *buf, size_t size)
{
    static const char *const secret[] = { "AT+CPIN=", "AT+CLCK=", "AT+CPWD=" };
    for (size_t i = 0; i < sizeof secret / sizeof *secret; i++)
        if (!strncasecmp(line, secret[i], strlen(secret[i]))) {
            snprintf(buf, size, "%s****", secret[i]);
            return buf;
        }
    return line;
}

void modem_note(const char *mark, const char *text)
{
    char hidden[24], out[160];
    const uint32_t t = uptime_ms();
    text = masked(text, hidden, sizeof hidden);
    if (modem_log_console) console_line("[AT] %s %s", mark, text);
    if (log_fd < 0) return;
    int n = snprintf(out, sizeof out, "%6u.%03u %s %s\n", (unsigned)(t / 1000u), (unsigned)(t % 1000u), mark, text);
    if (n >= (int)sizeof out) { n = (int)sizeof out - 1; out[n - 1] = '\n'; }
    (void)!write(log_fd, out, (size_t)n);
}

void modem_send(const char *cmd)
{
    char line[128];
    modem_note(">", cmd);
    snprintf(line, sizeof line, "%s\r", cmd);
    (void)at_write(line);
}

static bool gone(void) { return module_lost() || restart; }

/* The next line that is not empty. Keeps an unfinished one for the next time. */
static bool read_line(char *line, size_t size, uint32_t ms)
{
    static char buf[128];
    static size_t len;
    char c;
    if (!line) { len = 0; return false; }                    /* start afresh */
    while (xStreamBufferReceive(at_rx, &c, 1, pdMS_TO_TICKS(ms))) {
        if (c != '\r' && c != '\n') {
            if (len < sizeof buf - 1) buf[len++] = c;
            continue;
        }
        if (!len) continue;
        buf[len] = 0;
        len = 0;
        snprintf(line, size, "%s", buf);
        modem_note("<", line);
        return true;
    }
    return false;
}

static bool is_error(const char *line)
{
    return !strncmp(line, "ERROR", 5) || !strncmp(line, "+CME ERROR", 10) || !strncmp(line, "+CMS ERROR", 10);
}

/* Messages the module sends by itself while it starts. */
static bool is_chatter(const char *line)
{
    static const char *const known[] = { "*ATREADY", "+CPIN:", "SMS DONE", "PB DONE", "+CREG:", "+CEREG:", "+CGREG:", "+CGEV", "+SIMCARD" };
    for (size_t i = 0; i < sizeof known / sizeof *known; i++)
        if (!strncmp(line, known[i], strlen(known[i]))) return true;
    return false;
}

typedef enum { AT_OK, AT_ERROR, AT_SILENT } at_result_t;

/* One command and its answer, only while the module starts. want: the start of the line to keep,
 * or NULL for the first line that looks like an answer. An error's own text is kept too. */
static at_result_t ask(const char *cmd, const char *want, char *answer, size_t size, uint32_t ms)
{
    char line[128], ignored[2];
    if (!answer) { answer = ignored; size = sizeof ignored; }
    answer[0] = 0;
    modem_send(cmd);
    for (const uint32_t start = uptime_ms(); uptime_ms() - start < ms && !gone(); ) {
        if (!read_line(line, sizeof line, 50)) continue;
        if (!strcmp(line, "OK")) return AT_OK;
        if (is_error(line)) { snprintf(answer, size, "%.*s", (int)size - 1, line); return AT_ERROR; }
        if (answer[0] || !strncasecmp(line, "AT", 2) || (want ? strncmp(line, want, strlen(want)) != 0 : is_chatter(line))) continue;
        const char *text = line[0] == '+' && strchr(line, ':') ? strchr(line, ':') + 1 : line;
        snprintf(answer, size, "%.*s", (int)size - 1, text + strspn(text, " "));
    }
    return AT_SILENT;
}

static bool pause_ms(uint32_t ms)
{
    char line[128];
    for (const uint32_t start = uptime_ms(); uptime_ms() - start < ms && !gone(); ) (void)read_line(line, sizeof line, 50);
    return !gone();
}

/* ---- SIM ---- */

static void state_is(const char *text) { modem_info.state = text; }

static int tries_left(void)
{
    char a[40];
    modem_info.tries = ask("AT+SPIC", "+SPIC:", a, sizeof a, 5000) == AT_OK && a[0] >= '0' && a[0] <= '9' ? atoi(a) : -1;
    return modem_info.tries;
}

/* Sends a PIN and reports what came of it. */
static void enter_pin(const char *pin)
{
    char cmd[24], a[64];
    snprintf(cmd, sizeof cmd, "AT+CPIN=%s", pin);
    const at_result_t r = ask(cmd, "+CME", a, sizeof a, 15000);
    memset(cmd, 0, sizeof cmd);
    if (r == AT_OK) return;
    if (r == AT_SILENT) { if (!gone()) console_line("[module] no answer to the PIN"); return; }
    const int left = tries_left();
    if (left >= 0) console_line("[module] the SIM rejects the PIN, %d tries left (%s)", left, a);
    else console_line("[module] the SIM rejects the PIN (%s)", a);
}

static bool unlock_sim(void)
{
    char a[64];
    unsigned failures = 0;
    bool asked = false, tried_stored = false, told_puk = false;
    while (!gone()) {
        const at_result_t r = ask("AT+CPIN?", "+CPIN:", a, sizeof a, 5000);
        if (gone()) return false;
        if (r == AT_OK && !strcmp(a, "READY")) { if (modem_info.tries >= 0) (void)tries_left(); return !gone(); }
        if (r == AT_OK && !strncmp(a, "SIM PUK", 7)) {
            state_is("SIM is locked, needs its PUK");
            if (!told_puk) console_line("[module] the SIM is locked and needs its PUK. Unlock it in a phone, then type 'module restart'");
            told_puk = true;
            pause_ms(2000);
            continue;
        }
        if (r != AT_OK || strcmp(a, "SIM PIN")) {            /* a SIM takes a few seconds to start */
            if (++failures == 10) {
                state_is("no usable SIM");
                console_line("[module] no usable SIM (%s)", a[0] ? a : "no answer");
            }
            pause_ms(failures < 10 ? 1000 : 5000);
            continue;
        }

        const int left = tries_left();
        if (gone()) return false;
        if (modem_config.pin[0] && !tried_stored && left == 3) {
            tried_stored = true;
            console_line("[module] entering the SIM PIN");
            enter_pin(modem_config.pin);
            pause_ms(1000);
            continue;
        }
        state_is("SIM needs its PIN");
        if (!asked) {
            if (modem_config.pin[0] && !tried_stored && left >= 0)
                console_line("[module] a wrong PIN was entered before, so the stored one is not sent by itself");
            else if (modem_config.pin[0] && !tried_stored)
                console_line("[module] cannot see how many PIN tries are left, so the stored PIN is not sent by itself");
            if (left >= 0) console_line("[module] the SIM needs its PIN, %d tries left: type 'pin 1234'", left);
            else console_line("[module] the SIM needs its PIN: type 'pin 1234'");
        }
        asked = true;
        char pin[9];
        wants_pin = true;
        const bool got = xQueueReceive(typed_pin, pin, 0);
        if (got) {
            wants_pin = asked = false;
            enter_pin(pin);
            memset(pin, 0, sizeof pin);
            pause_ms(500);
            continue;
        }
        for (int i = 0; i < 100 && !gone() && !uxQueueMessagesWaiting(typed_pin); i++) pause_ms(100);
    }
    return false;
}

pin_reply_t modem_pin(const char *pin, bool force)
{
    char copy[9];
    if (!wants_pin) return PIN_NOT_NEEDED;
    if (modem_info.tries == 1 && !force) return PIN_LAST_TRY;
    snprintf(copy, sizeof copy, "%s", pin);
    wants_pin = false;
    xQueueOverwrite(typed_pin, copy);
    return PIN_SENT;
}

/* ---- network ---- */

/* "0,1" or "0,1,LAC,CI": the second number says whether the module is registered. */
static int registration(const char *cmd, const char *want)
{
    char a[64];
    const char *comma;
    return ask(cmd, want, a, sizeof a, 5000) == AT_OK && (comma = strchr(a, ',')) ? atoi(comma + 1) : -1;
}

static void describe_network(bool roaming)
{
    char a[64] = "";
    (void)ask("AT+COPS?", "+COPS:", a, sizeof a, 5000);
    char *from = strchr(a, '"'), *to = from ? strchr(from + 1, '"') : NULL;
    const int act = to && to[1] == ',' ? atoi(to + 2) : -1;
    if (to) *to = 0;
    const char *kind = act == 7 ? "LTE" : act == 0 || act == 1 || act == 3 ? "2G" : act >= 2 && act <= 6 ? "3G" : "unknown type";
    snprintf(modem_info.network, sizeof modem_info.network, "%.20s, %s%s", to ? from + 1 : "unknown", kind, roaming ? ", roaming" : "");
    (void)ask("AT+CSQ", "+CSQ:", a, sizeof a, 5000);
    const int rssi = a[0] >= '0' && a[0] <= '9' ? atoi(a) : 99;
    modem_info.signal_dbm = rssi <= 31 ? rssi * 2 - 113 : 0;
}

static bool wait_for_network(void)
{
    bool told = false, refused = false;
    while (!gone()) {
        const int cs = registration("AT+CREG?", "+CREG:"), lte = registration("AT+CEREG?", "+CEREG:");
        if (gone()) return false;
        if (cs == 1 || cs == 5 || lte == 1 || lte == 5) { describe_network(cs == 5 || lte == 5); return !gone(); }
        state_is("searching for a network");
        if (!told) console_line("[module] searching for a network");
        told = true;
        if ((cs == 3 || lte == 3) && !refused) { console_line("[module] the network refuses this SIM"); refused = true; }
        pause_ms(2000);
    }
    return false;
}

/* ---- start-up ---- */

static bool bring_up(void)
{
    char a[64];
    static bool told_silent;
    int tries = 0;
    state_is("starting module");
    modem_info.tries = -1;
    modem_info.network[0] = 0;
    while (ask("AT", NULL, NULL, 0, 1000) != AT_OK) {        /* it may still be starting */
        if (gone()) return false;
        if (++tries == 10) {
            if (!told_silent) console_line("[module] not responding");
            told_silent = true;
            return false;
        }
    }
    told_silent = false;
    (void)ask("ATE0", NULL, NULL, 0, 2000);                  /* no echo */
    (void)ask("AT+CMEE=2", NULL, NULL, 0, 2000);             /* errors in words */
    (void)ask("AT+CHUP", NULL, NULL, 0, 5000);               /* ends a call from before a reboot */
    (void)ask("AT+CGMM", NULL, modem_info.model, sizeof modem_info.model, 2000);
    (void)ask("AT+CGMR", NULL, modem_info.firmware, sizeof modem_info.firmware, 2000);
    console_line("[module] %s, firmware %s", modem_info.model, modem_info.firmware);

    if (!unlock_sim() || !wait_for_network()) return false;
    if (modem_info.signal_dbm) console_line("[module] network %s, signal %d dBm", modem_info.network, modem_info.signal_dbm);
    else console_line("[module] network %s, signal unknown", modem_info.network);

    if (!strncmp(modem_config.audio_start, "AT+CPCMREG=", 11) && ask("AT+CPCMREG=?", NULL, NULL, 0, 2000) == AT_ERROR)
        console_line("[module] this firmware does not know AT+CPCMREG, so it probably has no audio over USB");
    if (modem_config.audio_format[0] && ask(modem_config.audio_format, NULL, a, sizeof a, 5000) == AT_ERROR) {
        state_is("module refuses the audio format");
        console_line("[module] refuses %s (%s). Change audio_format in the settings, then type 'module restart'",
                     modem_config.audio_format, a);
        while (pause_ms(1000)) { }
    }
    return !gone();
}

bool modem_restart(void)
{
    if (!strcmp(modem_info.state, "no module")) return false;
    restart = true;
    return true;
}

static void modem_task(void *arg)
{
    static const struct { const char *text; event_type_t type; } known[] = {
        { "OK", EV_AT_OK }, { "ERROR", EV_AT_ERROR }, { "+CME ERROR", EV_AT_ERROR }, { "VOICE CALL: BEGIN", EV_ANSWERED },
        { "VOICE CALL: END", EV_REMOTE_END }, { "NO CARRIER", EV_REMOTE_END }, { "NO ANSWER", EV_REMOTE_END }, { "BUSY", EV_BUSY } };
    char line[128];
    bool told = false;
    (void)arg;
    for (;;) {
        if (!module_open()) {
            const bool denied = (access(modem_config.at_path, R_OK | W_OK) && errno == EACCES) ||
                                (access(modem_config.pcm_path, R_OK | W_OK) && errno == EACCES);
            if (!told && denied) console_line("[module] no permission for its ports (Arch: group uucp; Debian, Ubuntu: dialout)");
            else if (!told) console_line("[module] not connected, waiting %s",
                                    modem_config.real ? "for its USB ports" : "(start tools/phone.py)");
            told = true;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        told = restart = false;
        (void)read_line(NULL, 0, 0);
        const bool up = bring_up();
        if (up) {
            state_is("ready");
            call_post(&(event_t){ .type = EV_MODULE_UP });
            while (!gone()) {
                if (!read_line(line, sizeof line, 50)) continue;
                if (modem_show_answers && strcmp(line, "OK") && strcmp(line, "ERROR") && strncasecmp(line, "AT", 2)) console_line("%s", line);
                for (size_t i = 0; i < sizeof known / sizeof *known; i++)
                    if (!strncmp(line, known[i].text, strlen(known[i].text))) {
                        call_post(&(event_t){ .type = known[i].type });
                        break;
                    }
            }
        }
        wants_pin = false;
        xQueueReset(typed_pin);
        if (module_lost()) console_line("[module] disconnected");
        state_is("no module");
        if (up) call_post(&(event_t){ .type = EV_MODULE_DOWN });
        module_close();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void modem_init(void)
{
    if (modem_config.log_path[0]) {
        log_fd = open(modem_config.log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (log_fd < 0) die("cannot write the AT log");
        modem_note("--", "gsm_device started");
    }
    typed_pin = xQueueCreate(1, 9);
    if (!typed_pin) die("out of FreeRTOS heap");
    xTaskCreate(modem_task, "modem", 1024, NULL, 3, NULL);
}
