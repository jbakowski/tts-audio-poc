/* The "hardware": UART and module ports. The FreeRTOS tick hook runs in a signal handler and plays
 * the part of the receive interrupts. */
#define _GNU_SOURCE
#include "device.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

StreamBufferHandle_t uart_rx, at_rx, pcm_rx;
volatile bool uart_closed;
bool uart_is_terminal;

static io_config_t config;
static int uart_in = 0, uart_out = 1;
static volatile int at_fd = -1, pcm_fd = -1;
static volatile bool lost;
static struct termios saved_tty;
static int saved_flags = -1;
static bool tty_changed;

/* ---- "interrupts" ---- */

/* Returns false when the other side is gone. */
static bool receive(int fd, StreamBufferHandle_t sb, size_t chunk)
{
    uint8_t buf[2048];
    const size_t room = xStreamBufferSpacesAvailable(sb);
    if (chunk > room) chunk = room;
    if (chunk == 0) return true;                 /* overrun: leave it in the port */
    const ssize_t n = read(fd, buf, chunk);
    if (n > 0) xStreamBufferSendFromISR(sb, buf, (size_t)n, NULL);
    return n > 0 || (n < 0 && (errno == EAGAIN || errno == EINTR));
}

void vApplicationTickHook(void)
{
    const int saved = errno;
    if (!uart_closed && !receive(uart_in, uart_rx, 64) && !config.uart_pty) uart_closed = true;
    if (at_fd >= 0 && !lost && !receive(at_fd, at_rx, 256)) lost = true;
    if (pcm_fd >= 0 && !lost && !receive(pcm_fd, pcm_rx, 2048)) lost = true;
    errno = saved;
}

/* ---- UART ---- */

void io_restore_terminal(void)
{
    if (tty_changed) tcsetattr(uart_in, TCSANOW, &saved_tty);
    if (saved_flags >= 0) fcntl(0, F_SETFL, saved_flags);
}

void io_init(const io_config_t *cfg)
{
    config = *cfg;
    uart_rx = xStreamBufferCreate(1024, 1);
    at_rx = xStreamBufferCreate(1024, 1);
    pcm_rx = xStreamBufferCreate(16 * FRAME_PCM_BYTES, 1);
    if (!uart_rx || !at_rx || !pcm_rx) die("out of FreeRTOS heap");

    if (cfg->uart_pty) {
        const char *inherited = getenv("GSM_SIM_PTY");       /* keep the same port across a reboot */
        int master = inherited ? atoi(inherited) : posix_openpt(O_RDWR | O_NOCTTY);
        struct termios t;
        char num[12];
        if (master < 0 || grantpt(master) || unlockpt(master)) die("cannot create the UART pseudo-terminal");
        if (!inherited) {
            int slave = open(ptsname(master), O_RDWR | O_NOCTTY);      /* stays open: no hang-up between users */
            if (slave < 0 || tcgetattr(slave, &t)) die("cannot open the UART pseudo-terminal");
            cfmakeraw(&t);
            tcsetattr(slave, TCSANOW, &t);
            snprintf(num, sizeof num, "%d", master);
            setenv("GSM_SIM_PTY", num, 1);
            printf("UART on %s\n", ptsname(master));
            fflush(stdout);
        }
        uart_in = uart_out = master;
        uart_is_terminal = true;
        fcntl(master, F_SETFL, fcntl(master, F_GETFL) | O_NONBLOCK);
        return;
    }
    uart_is_terminal = isatty(0) && isatty(1);
    saved_flags = fcntl(0, F_GETFL);
    if (uart_is_terminal && tcgetattr(0, &saved_tty) == 0) {
        struct termios t = saved_tty;
        cfmakeraw(&t);
        tcsetattr(0, TCSANOW, &t);
        tty_changed = true;
    }
    fcntl(0, F_SETFL, saved_flags | O_NONBLOCK);
}

static bool write_all(int fd, const void *data, size_t len, uint32_t timeout_ms)
{
    const uint8_t *p = data;
    while (len) {
        const ssize_t n = write(fd, p, len);
        if (n > 0) { p += n; len -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno != EAGAIN) return false;
        if (timeout_ms-- == 0) return false;
        vTaskDelay(1);
    }
    return true;
}

void uart_write(const void *data, size_t len)
{
    /* With a pseudo-terminal nobody may be reading: drop output, as a real UART would. */
    (void)write_all(uart_out, data, len, config.uart_pty ? 20 : 5000);
}

/* ---- module ports, opened by the modem task ---- */

static int open_port(const char *path)
{
    struct termios t;
    const int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    if (tcgetattr(fd, &t)) { close(fd); return -1; }         /* only a terminal device can be the module */
    cfmakeraw(&t);
    tcsetattr(fd, TCSANOW, &t);
    tcflush(fd, TCIOFLUSH);
    return fd;
}

bool module_open(void)
{
    const int a = open_port(config.at_path);
    if (a < 0) return false;
    const int p = open_port(config.pcm_path);
    if (p < 0) { close(a); return false; }
    xStreamBufferReset(at_rx);
    xStreamBufferReset(pcm_rx);
    taskENTER_CRITICAL();
    lost = false;
    at_fd = a;
    pcm_fd = p;
    taskEXIT_CRITICAL();
    return true;
}

void module_close(void)
{
    taskENTER_CRITICAL();
    const int a = at_fd, p = pcm_fd;
    at_fd = pcm_fd = -1;
    taskEXIT_CRITICAL();
    if (a >= 0) close(a);
    if (p >= 0) close(p);
}

bool module_lost(void) { return lost; }
bool at_write(const char *text) { return at_fd >= 0 && write_all(at_fd, text, strlen(text), 1000); }
bool pcm_write(const void *data, size_t len) { return pcm_fd >= 0 && write_all(pcm_fd, data, len, 1000); }
