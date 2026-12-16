/* UART console: echo, line editing, tab completion, history, and output from other tasks that does not garble
 * a half-typed command. */
#include "device.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define LINE_MAX_LEN 120u
#define HISTORY      16u

static SemaphoreHandle_t mutex;
static bool interactive, editing;
static char edit[LINE_MAX_LEN + 1];
static size_t edit_len;
static char history[HISTORY][LINE_MAX_LEN + 1];
static uint32_t history_count;

static void put(const char *s) { uart_write(s, strlen(s)); }

static void draw_prompt(void)
{
    put("\r\x1b[Kgsm:");
    put(shell_cwd);
    put("> ");
    uart_write(edit, edit_len);
}

void console_init(bool plain)
{
    interactive = uart_is_terminal && !plain;
    mutex = xSemaphoreCreateMutex();
    if (!mutex) die("out of FreeRTOS heap");
}

void console_line(const char *fmt, ...)
{
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 3) n = (int)sizeof buf - 3;
    if (uart_is_terminal) buf[n++] = '\r';
    buf[n++] = '\n';

    const bool running = xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED;
    if (running) xSemaphoreTake(mutex, portMAX_DELAY);
    if (interactive && editing) put("\r\x1b[K");
    uart_write(buf, (size_t)n);
    if (interactive && editing) draw_prompt();
    if (running) xSemaphoreGive(mutex);
}

static bool getch(char *c)
{
    while (xStreamBufferReceive(uart_rx, c, 1, pdMS_TO_TICKS(100)) == 0)
        if (uart_closed && xStreamBufferIsEmpty(uart_rx)) return false;
    return true;
}

static void recall(uint32_t index)
{
    strcpy(edit, index < history_count ? history[index % HISTORY] : "");
    edit_len = strlen(edit);
}

/* Only the shell task changes the line, so it may read it without the mutex. Looking up candidates
 * reads the filesystem and must not hold the mutex. */
static void complete(void)
{
    completion_t c = { .count = 0 };
    shell_complete(edit, &c);
    const size_t typed = c.count ? strlen(c.word) : 0, add = c.count ? strlen(c.common) - typed : 0;

    if (c.count == 0) {
        put("\a");
    } else if (add || c.count == 1) {
        char text[sizeof c.common + 1];
        const int n = snprintf(text, sizeof text, "%s%c", c.common + typed, c.count == 1 ? c.suffix : 0);
        const size_t len = c.count == 1 ? (size_t)n : add;
        xSemaphoreTake(mutex, portMAX_DELAY);
        if (edit_len + len <= LINE_MAX_LEN) {
            memcpy(edit + edit_len, text, len);
            edit_len += len;
            edit[edit_len] = 0;
            uart_write(text, len);
        }
        xSemaphoreGive(mutex);
    } else {
        xSemaphoreTake(mutex, portMAX_DELAY);
        editing = false;                         /* print the list without redrawing the prompt each time */
        put("\r\n");
        xSemaphoreGive(mutex);
        c = (completion_t){ .list = true };
        shell_complete(edit, &c);
        xSemaphoreTake(mutex, portMAX_DELAY);
        editing = true;
        draw_prompt();
        xSemaphoreGive(mutex);
    }
}

bool console_read(char *line, size_t size)
{
    uint32_t pos = history_count;
    bool ok = true, too_long = false;
    char c;

    xSemaphoreTake(mutex, portMAX_DELAY);
    edit_len = 0;
    edit[0] = 0;
    editing = true;
    if (interactive) draw_prompt();
    xSemaphoreGive(mutex);

    for (;;) {
        if (!getch(&c)) { ok = edit_len > 0; break; }        /* a last line without a newline still counts */
        if (c == '\r' || c == '\n') {
            if (c == '\n' && edit_len == 0 && interactive) continue;     /* CR LF */
            break;
        }
        if (c == '\t') {
            if (interactive) { complete(); continue; }
            c = ' ';
        }
        xSemaphoreTake(mutex, portMAX_DELAY);
        if (c == 0x1b) {                                     /* arrow keys; other sequences are ignored */
            char s[2] = { 0, 0 };
            if (xStreamBufferReceive(uart_rx, &s[0], 1, pdMS_TO_TICKS(20)) && s[0] == '[')
                xStreamBufferReceive(uart_rx, &s[1], 1, pdMS_TO_TICKS(20));
            if (s[1] == 'A' && pos > 0 && pos + HISTORY > history_count) recall(--pos);
            if (s[1] == 'B' && pos < history_count) recall(++pos);
            if (interactive) draw_prompt();
        } else if (c == 0x7f || c == '\b') {
            if (edit_len) { edit[--edit_len] = 0; if (interactive) put("\b \b"); }
        } else if (c == 0x03 || c == 0x15) {                 /* Ctrl-C, Ctrl-U */
            if (interactive && edit_len == 0 && c == 0x03) put("\r\x1b[K(Ctrl-D or 'sim exit' stops the simulator)\r\n");
            edit_len = 0;
            edit[0] = 0;
            if (interactive) draw_prompt();
        } else if (c == 0x04) {                              /* Ctrl-D */
            if (edit_len == 0) { xSemaphoreGive(mutex); ok = false; break; }
        } else if ((unsigned char)c >= 0x20 && c != 0x7f) {
            if (edit_len < LINE_MAX_LEN) {
                edit[edit_len++] = c;
                edit[edit_len] = 0;
                if (interactive) uart_write(&c, 1);
            } else {
                too_long = true;
            }
        }
        xSemaphoreGive(mutex);
    }

    xSemaphoreTake(mutex, portMAX_DELAY);
    editing = false;
    if (interactive) put("\r\n");
    snprintf(line, size, "%s", edit);
    if (edit_len && strncmp(edit, "pin ", 4) && (history_count == 0 || strcmp(history[(history_count - 1) % HISTORY], edit)))
        strcpy(history[history_count++ % HISTORY], edit);
    xSemaphoreGive(mutex);
    if (too_long) {
        console_line("ERROR: line too long");
        line[0] = 0;
    }
    return ok;
}
