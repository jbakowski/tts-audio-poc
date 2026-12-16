#define _GNU_SOURCE
#include "device.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "flash_sim.h"

char **device_argv;

uint32_t uptime_ms(void)
{
    static uint64_t start;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    const uint64_t now = (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
    if (!start) start = now;
    return (uint32_t)(now - start);
}

void device_exit(int code)
{
    io_restore_terminal();
    _exit(code);
}

void die(const char *what)
{
    io_restore_terminal();
    (void)!write(2, "error: ", 7);
    (void)!write(2, what, strlen(what));
    (void)!write(2, "\n", 1);
    _exit(1);
}

void assert_failed(const char *file, int line)
{
    char buf[200];
    snprintf(buf, sizeof buf, "FreeRTOS assert at %s:%d", file, line);
    die(buf);
}

void vApplicationIdleHook(void) { usleep(1000); }        /* do not burn a CPU core */

static void on_signal(int sig) { (void)sig; device_exit(0); }

static void usage(void)
{
    fputs("usage: gsm_device --fs IMAGE.lfs [options]\n"
          "  --fs FILE        littlefs image to boot with, from tools/pack.py or littlefs-python\n"
          "  --uart pty       use a pseudo-terminal as the UART instead of this terminal\n"
          "  --plain          no prompt, echo or line editing (automatic when stdin is not a terminal)\n"
          "  --timing MODE    flash speed: typical (default), worst or off\n"
          "  --module FILE    settings for a real module: ports, SIM PIN, phone number (module.conf.example)\n"
          "  --at PATH        module AT port (default /tmp/gsm_at)\n"
          "  --pcm PATH       module PCM port (default /tmp/gsm_pcm)\n"
          "  --ring-timeout S give up when nobody answers (default 60)\n", stderr);
    exit(2);
}

int main(int argc, char **argv)
{
    io_config_t io = { NULL, NULL, false };
    const char *image = NULL, *timing = "typical", *at_path = NULL, *pcm_path = NULL;
    bool plain = false;

    device_argv = argv;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--plain")) { plain = true; continue; }
        if (!v) usage();
        i++;
        if (!strcmp(a, "--fs")) image = v;
        else if (!strcmp(a, "--uart") && !strcmp(v, "pty")) io.uart_pty = true;
        else if (!strcmp(a, "--timing")) timing = v;
        else if (!strcmp(a, "--module")) { modem_config.real = true; modem_load_config(v); }
        else if (!strcmp(a, "--at")) at_path = v;
        else if (!strcmp(a, "--pcm")) pcm_path = v;
        else if (!strcmp(a, "--ring-timeout") && atoi(v) > 0) call_ring_timeout_ms = (uint32_t)atoi(v) * 1000u;
        else usage();
    }
    if (!image) usage();
    if (at_path) snprintf(modem_config.at_path, sizeof modem_config.at_path, "%s", at_path);
    if (pcm_path) snprintf(modem_config.pcm_path, sizeof modem_config.pcm_path, "%s", pcm_path);
    io.at_path = modem_config.at_path;
    io.pcm_path = modem_config.pcm_path;

    /* A simulated reboot is an exec of this program, which inherits a blocked signal mask. */
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    (void)uptime_ms();

    storage_init(image);
    io_init(&io);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
    console_init(plain);
    audio_init();
    call_init();
    modem_init();
    sim_init();
    if (!sim_set_timing(timing)) die("--timing must be typical, worst or off");
    storage_boot_report();
    xTaskCreate(shell_task, "shell", 1024, NULL, 2, NULL);
    vTaskStartScheduler();
    die("scheduler stopped");
}
