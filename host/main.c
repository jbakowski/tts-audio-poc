/* gsm_poc load   FLASH.img LIBRARY.bin                     write a library to the inactive slot
 * gsm_poc play   FLASH.img A B C OUT.wav                   render the message to a file
 * gsm_poc stream FLASH.img A B C AT_PORT PCM_PORT NUMBER [rx|timer]
 *                                                          place a call and stream the message */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "flash_sim.h"
#include "player.h"

static const player_config_t config = { .lead_in_ms = 1000, .repeat_gap_ms = 1500, .repeats = 2 };
static player_t player;
static audio_lib_t lib;

static int die(const char *what) { fprintf(stderr, "error: %s\n", what); return 1; }

static int cmd_load(const char *img, const char *path)
{
    audio_lib_header_t h;
    audio_lib_update_t u;
    uint8_t buf[1024];
    size_t n;
    FILE *f = fopen(path, "rb");

    if (flash_sim_load(img)) return die("flash image is not 64 MB");
    if (!f || fread(&h, sizeof h, 1, f) != 1) return die("cannot read the library");
    if (audio_lib_update_begin(&u, &h) != LIB_OK) return die("library header rejected");
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        if (audio_lib_update_write(&u, buf, n) != LIB_OK) return die("write failed");
    fclose(f);
    if (audio_lib_update_commit(&u) != LIB_OK) return die("library failed verification");
    if (flash_sim_save(img)) return die("cannot save the flash image");
    printf("library written to slot %d, sequence %u, %u clips\n", u.slot_addr == AUDIO_SLOT1_ADDR,
           u.hdr.sequence, u.hdr.entry_count);
    return 0;
}

static int prepare(const char *img, char **ids)
{
    uint16_t id[PLAYER_CLIPS];
    for (size_t i = 0; i < PLAYER_CLIPS; i++) id[i] = (uint16_t)strtoul(ids[i], NULL, 10);
    if (flash_sim_load(img)) return die("flash image is not 64 MB");
    const bool ok = audio_lib_open(&lib) == LIB_OK;
    if (!ok) fprintf(stderr, "no valid library, using the fallback tone\n");
    player_start(&player, ok ? &lib : NULL, id, &config);
    if (ok && player.missing_clips) fprintf(stderr, "%u clip(s) missing or damaged, skipped\n", player.missing_clips);
    player_service(&player);                    /* prefill before the call is answered */
    return 0;
}

static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static int cmd_play(const char *img, char **ids, const char *out)
{
    uint8_t frame[FRAME_PCM_BYTES], h[44] = "RIFF....WAVEfmt ";
    uint32_t bytes = 0;
    if (prepare(img, ids)) return 1;
    FILE *f = fopen(out, "wb");
    if (!f) return die("cannot write the WAV file");
    fwrite(h, 1, sizeof h, f);
    for (player_service(&player); !player_finished(&player); player_service(&player)) {
        player_pull(&player, frame, sizeof frame);
        fwrite(frame, 1, sizeof frame, f);
        bytes += sizeof frame;
    }
    put32(h + 4, 36 + bytes);
    put32(h + 16, 16);
    put32(h + 20, 1 | 1u << 16);                /* PCM, mono */
    put32(h + 24, 16000);
    put32(h + 28, 32000);
    put32(h + 32, 2 | 16u << 16);
    memcpy(h + 36, "data", 4);
    put32(h + 40, bytes);
    rewind(f);
    fwrite(h, 1, sizeof h, f);
    fclose(f);
    printf("%s: %.2f s, underrun bytes %u\n", out, bytes / 32000.0, player.underrun_bytes);
    return 0;
}

static int open_port(const char *path)
{
    struct termios t;
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { perror(path); return -1; }
    if (tcgetattr(fd, &t) == 0) { cfmakeraw(&t); tcsetattr(fd, TCSANOW, &t); tcflush(fd, TCIOFLUSH); }
    return fd;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* Collects AT responses; returns true once one of the two strings has been seen. */
static char at_buf[4096];
static size_t at_len;
static bool at_poll(int fd, const char *want)
{
    ssize_t n = read(fd, at_buf + at_len, sizeof at_buf - 1 - at_len);
    if (n > 0) at_len += (size_t)n;
    at_buf[at_len] = 0;
    if (strstr(at_buf, want)) return true;
    if (at_len > sizeof at_buf / 2) { memmove(at_buf, at_buf + at_len - 64, 64); at_len = 64; }
    return false;
}

static bool at_wait(int fd, const char *want, double timeout)
{
    for (double end = now() + timeout; now() < end;) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (at_poll(fd, want)) return true;
        if (strstr(at_buf, "ERROR") || strstr(at_buf, "NO CARRIER") || strstr(at_buf, "BUSY")) return false;
        poll(&p, 1, 50);
    }
    return false;
}

static bool at_cmd(int fd, const char *cmd, const char *want, double timeout)
{
    at_len = 0;
    dprintf(fd, "%s\r", cmd);
    bool ok = at_wait(fd, want, timeout);
    printf("%-18s %s\n", cmd, ok ? want : "FAILED");
    return ok;
}

static int cmd_stream(const char *img, char **ids, const char *at, const char *pcm, const char *number, bool rx_paced)
{
    char dial[64];
    uint8_t rx[4096], tx[4096];
    size_t owed = 0, rx_total = 0, tx_total = 0;
    int at_fd = open_port(at), fd = open_port(pcm);
    if (at_fd < 0 || fd < 0) return 1;
    if (strspn(number, "+0123456789") != strlen(number) || strlen(number) > 20) return die("bad phone number");
    snprintf(dial, sizeof dial, "ATD%s;", number);

    if (!at_cmd(at_fd, "AT", "OK", 2) || !at_cmd(at_fd, "AT+CPCMFRM=1", "OK", 2)) return 1;
    if (!at_cmd(at_fd, dial, "OK", 5)) return 1;
    if (prepare(img, ids)) return 1;
    if (!at_wait(at_fd, "VOICE CALL: BEGIN", 60)) return die("call not answered");
    if (!at_cmd(at_fd, "AT+CPCMREG=1", "OK", 2)) return 1;

    double start = now(), last_rx = start;
    bool hung_up = false;
    at_len = 0;
    while (!player_finished(&player)) {
        struct pollfd p[2] = { { .fd = fd, .events = POLLIN }, { .fd = at_fd, .events = POLLIN } };
        poll(p, 2, 5);
        if (at_poll(at_fd, "VOICE CALL: END") || strstr(at_buf, "NO CARRIER")) { hung_up = true; break; }

        ssize_t n = read(fd, rx, sizeof rx);    /* always drain, even in timer mode */
        if (n > 0) { rx_total += (size_t)n; last_rx = now(); }
        else if (now() - last_rx > 2) { fprintf(stderr, "no PCM from the module for 2 s\n"); break; }
        if (rx_paced) { if (n > 0) owed += (size_t)n; }
        else owed = (size_t)((now() - start) / 0.020) * FRAME_PCM_BYTES - tx_total;

        player_service(&player);
        while (owed >= 2) {                     /* whole samples only */
            size_t len = owed < sizeof tx ? owed & ~(size_t)1 : sizeof tx;
            player_pull(&player, tx, len);
            for (size_t done = 0; done < len;) {
                ssize_t w = write(fd, tx + done, len - done);
                if (w > 0) { done += (size_t)w; continue; }
                if (w < 0 && errno != EAGAIN && errno != EINTR) return die("PCM port write failed");
                struct pollfd o = { .fd = fd, .events = POLLOUT };
                if (poll(&o, 1, 1000) == 0) return die("module stopped accepting PCM");
            }
            owed -= len;
            tx_total += len;
            player_service(&player);
        }
    }
    printf("%s after %.2f s: received %zu bytes, sent %zu, underrun bytes %u\n", hung_up ? "remote hung up" : "done",
           now() - start, rx_total, tx_total, player.underrun_bytes);
    if (!hung_up) usleep(300000);               /* let the module play what it has buffered */
    at_cmd(at_fd, "AT+CPCMREG=0", "OK", 2);
    if (!hung_up) at_cmd(at_fd, "AT+CHUP", "OK", 5);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 4 && !strcmp(argv[1], "load")) return cmd_load(argv[2], argv[3]);
    if (argc == 7 && !strcmp(argv[1], "play")) return cmd_play(argv[2], argv + 3, argv[6]);
    if ((argc == 9 || argc == 10) && !strcmp(argv[1], "stream"))
        return cmd_stream(argv[2], argv + 3, argv[6], argv[7], argv[8], argc == 9 || strcmp(argv[9], "timer"));
    fprintf(stderr, "usage: gsm_poc load FLASH.img LIBRARY.bin\n"
                    "       gsm_poc play FLASH.img A B C OUT.wav\n"
                    "       gsm_poc stream FLASH.img A B C AT_PORT PCM_PORT NUMBER [rx|timer]\n");
    return 2;
}
