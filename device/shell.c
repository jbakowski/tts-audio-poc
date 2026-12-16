/* UART commands. Every command ends with OK or ERROR: reason; lines starting with + or [ come on
 * their own, from other tasks. */
#include "device.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "flash_sim.h"

#define PATH_SIZE 96u
#define MAX_ARGS  6

char shell_cwd[PATH_SIZE] = "/";

static void ok(void) { console_line("OK"); }
static void error(const char *why) { console_line("ERROR: %s", why); }

static const char *lfs_error(int err)
{
    switch (err) {
    case LFS_ERR_NOENT:       return "no such file or folder";
    case LFS_ERR_NOTDIR:      return "not a folder";
    case LFS_ERR_ISDIR:       return "that is a folder";
    case LFS_ERR_NAMETOOLONG: return "name too long";
    case LFS_ERR_CORRUPT:     return "filesystem is damaged";
    default:                  return "filesystem error";
    }
}

static bool parse_number(const char *s, unsigned long max, uint32_t *out)
{
    char *end;
    const unsigned long v = strtoul(s, &end, 0);
    if (*s < '0' || *s > '9' || *end || v > max) return false;
    *out = (uint32_t)v;
    return true;
}

/* Absolute path without "." and "..". */
static bool resolve(char out[PATH_SIZE], const char *arg)
{
    char in[PATH_SIZE * 2];
    if (snprintf(in, sizeof in, "%s/%s", arg[0] == '/' ? "" : shell_cwd, arg) >= (int)sizeof in) return false;
    size_t len = 0;
    for (const char *p = in; *p; ) {
        while (*p == '/') p++;
        const char *q = p;
        while (*q && *q != '/') q++;
        const size_t n = (size_t)(q - p);
        if (n == 2 && p[0] == '.' && p[1] == '.') {
            while (len && out[len - 1] != '/') len--;
            if (len) len--;
        } else if (n && !(n == 1 && p[0] == '.')) {
            if (len + n + 2 > PATH_SIZE) return false;
            out[len++] = '/';
            memcpy(out + len, p, n);
            len += n;
        }
        p = q;
    }
    if (len == 0) out[len++] = '/';
    out[len] = 0;
    return true;
}

static bool need_fs(void)
{
    if (store.mounted) return true;
    error("littlefs is not mounted");
    return false;
}

/* Only one entry is read per lock, so a listing never holds up the decoder while it prints. */
static int dir_next(lfs_dir_t *d, struct lfs_info *info)
{
    int r;
    do {
        storage_lock(UINT32_MAX);
        r = lfs_dir_read(&store.lfs, d, info);
        storage_unlock();
    } while (r > 0 && (!strcmp(info->name, ".") || !strcmp(info->name, "..")));
    return r;
}

static int dir_open(lfs_dir_t *d, const char *path)
{
    storage_lock(UINT32_MAX);
    const int r = lfs_dir_open(&store.lfs, d, path);
    storage_unlock();
    return r;
}

static void dir_close(lfs_dir_t *d)
{
    storage_lock(UINT32_MAX);
    (void)lfs_dir_close(&store.lfs, d);
    storage_unlock();
}

int shell_category(const char *word)
{
    int found = -1;
    for (int c = 0; *word && c < CLIP_CATEGORIES; c++)
        if (!strncmp(word, clip_category_names[c], strlen(word))) found = found < 0 ? c : -2;
    return found < 0 ? -1 : found;               /* "a" could be area or alarm */
}

/* ---- calls ---- */

static void cmd_call(int argc, char **argv)
{
    event_t e = { .type = EV_START };
    if (argc < 4 || argc > 5) { error("usage: call AREA ZONE ALARM [phone number], e.g. call 1 2 1"); return; }
    for (int i = 0; i < 3; i++) {
        uint32_t v;
        const char *s = argv[i + 1];
        char digits[8];
        snprintf(digits, sizeof digits, "%s", s);
        while (digits[0] == '0' && digits[1]) memmove(digits, digits + 1, strlen(digits));   /* 001 is 1, not octal */
        if (strlen(s) > 5 || !parse_number(digits, 65535, &v)) { error("clip numbers are 0 to 65535"); return; }
        e.ids[i] = (uint16_t)v;
    }
    const char *number = argc == 5 ? argv[4] : modem_config.number;
    if (!number[0]) { error("give a phone number, or set 'number' in the module settings"); return; }
    const size_t len = strlen(number);
    if (len < 6 || len > 20 || strspn(number + (*number == '+'), "0123456789") != len - (*number == '+')) {
        error("bad phone number (short numbers, such as emergency numbers, are blocked)");
        return;
    }
    strcpy(e.number, number);
    switch (call_request(&e)) {
    case REPLY_NO_MODULE: console_line("ERROR: the module is not ready: %s", call_status().state); break;
    case REPLY_BUSY:      error("a call is in progress"); break;
    default:              ok(); break;
    }
}

static void cmd_hangup(int argc, char **argv)
{
    (void)argc; (void)argv;
    event_t e = { .type = EV_HANGUP };
    if (call_request(&e) == REPLY_OK) ok(); else error("no call");
}

static void cmd_status(int argc, char **argv)
{
    (void)argc; (void)argv;
    const call_status_t s = call_status();
    const audio_stats_t a = audio_stats();
    if (!s.active) {
        console_line("%s", s.state);
    } else {
        console_line("%s for %u.%u s: area %u, zone %u, alarm %u, to %s", s.state, (unsigned)(s.state_ms / 1000u),
                     (unsigned)(s.state_ms / 100u % 10u), s.ids[0], s.ids[1], s.ids[2], s.number);
        console_line("PCM buffer %u ms, lowest %u ms, dropouts %u ms", (unsigned)a.buffered_ms,
                     (unsigned)a.lowest_buffer_ms, (unsigned)a.underrun_ms);
    }
    ok();
}

static void cmd_set(int argc, char **argv)
{
    uint32_t v;
    if (argc == 3 && !strcmp(argv[1], "repeats") && parse_number(argv[2], 10, &v) && v) audio_config.repeats = (uint8_t)v;
    else if (argc == 3 && !strcmp(argv[1], "lead-in") && parse_number(argv[2], 10000, &v)) audio_config.lead_in_ms = (uint16_t)v;
    else if (argc == 3 && !strcmp(argv[1], "repeat-gap") && parse_number(argv[2], 10000, &v)) audio_config.repeat_gap_ms = (uint16_t)v;
    else if (argc == 3 && !strcmp(argv[1], "pace") && (!strcmp(argv[2], "module") || !strcmp(argv[2], "timer"))) audio_pace_timer = *argv[2] == 't';
    else if (argc != 1) { error("usage: set repeats 1-10 | set lead-in MS | set repeat-gap MS | set pace module|timer"); return; }
    console_line("repeats %u, lead-in %u ms, repeat-gap %u ms, pace %s", audio_config.repeats, audio_config.lead_in_ms,
                 audio_config.repeat_gap_ms, audio_pace_timer ? "timer" : "module");
    ok();
}

/* ---- module ---- */

static void cmd_module(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "restart")) {
        if (call_status().active) error("a call is in progress");
        else if (modem_restart()) ok();
        else error("no module");
        return;
    }
    if (argc != 1) { error("usage: module [restart]"); return; }
    const pcm_stats_t p = audio_pcm_stats();
    console_line("%s", modem_info.state);
    if (modem_info.model[0]) console_line("%s, firmware %s", modem_info.model, modem_info.firmware);
    if (modem_info.network[0]) console_line("network %s, signal %d dBm at start-up", modem_info.network, modem_info.signal_dbm);
    if (modem_info.tries >= 0) console_line("PIN tries left: %d", modem_info.tries);
    console_line("AT port %s, audio port %s, paced by the %s", modem_config.at_path, modem_config.pcm_path,
                 audio_pace_timer ? "clock" : "module");
    if (p.ms) console_line("last audio: %u bytes in, %u out, %u ms, %u bytes/s in, longest gap %u ms", (unsigned)p.bytes_in,
                           (unsigned)p.bytes_out, (unsigned)p.ms, (unsigned)((uint64_t)p.bytes_in * 1000u / p.ms), (unsigned)p.longest_gap_ms);
    ok();
}

static void cmd_pin(int argc, char **argv)
{
    const bool force = argc == 3 && !strcmp(argv[2], "force");
    if ((argc != 2 && !force) || !modem_pin_valid(argv[1])) { error("usage: pin 1234 (4 to 8 digits)"); return; }
    switch (modem_pin(argv[1], force)) {
    case PIN_NOT_NEEDED: error("the SIM is not waiting for a PIN"); break;
    case PIN_LAST_TRY:   error("only one try is left, then the SIM is locked. If you are sure: pin 1234 force"); break;
    default:             ok(); break;                        /* the result comes as a [module] line */
    }
}

static void cmd_at(int argc, char **argv)
{
    static char text[112];
    size_t n = 0;
    if (argc == 3 && !strcmp(argv[1], "log") && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"))) {
        modem_log_console = argv[2][1] == 'n';
        ok();
        return;
    }
    if (argc < 2) { error("usage: at log on|off | at AT+CSQ"); return; }
    if (strncasecmp(argv[1], "at", 2)) n = (size_t)snprintf(text, sizeof text, "AT");
    for (int i = 1; i < argc; i++) n += (size_t)snprintf(text + n, sizeof text - n, "%s%s", i > 1 ? " " : "", argv[i]);
    if (!strncasecmp(text, "AT+CPIN=", 8)) { error("use 'pin 1234', which watches the number of tries"); return; }
    if (!strncasecmp(text, "ATD", 3)) { error("use 'call'"); return; }
    event_t e = { .type = EV_RAW, .text = text };
    switch (call_request(&e)) {
    case REPLY_OK:        ok(); break;
    case REPLY_ERROR:     error("the module refused it"); break;
    case REPLY_SILENT:    error("no answer"); break;
    case REPLY_NO_MODULE: console_line("ERROR: the module is not ready: %s", call_status().state); break;
    default:              error("a call is in progress"); break;
    }
}

/* ---- clips ---- */

static void cmd_list(int argc, char **argv)
{
    static clip_reader_t r;
    (void)argc; (void)argv;
    unsigned count = 0, bad = 0;
    if (!need_fs()) return;
    for (uint8_t c = 0; c < CLIP_CATEGORIES; c++) {
        char path[16];
        lfs_dir_t d;
        struct lfs_info info;
        snprintf(path, sizeof path, "/audio/%s", clip_category_names[c]);
        if (dir_open(&d, path)) continue;
        while (dir_next(&d, &info) > 0) {
            uint16_t id;
            if (info.type != LFS_TYPE_REG || !clip_parse_name(info.name, &id)) continue;
            clip_header_t h = { .frame_count = 0 };
            const store_status_t st = storage_check(&r, c, id, &h);
            const uint32_t ms = h.frame_count * 20u;
            console_line("%-5s %3u  %3u.%02u s  %7u bytes  %-7s  %s", clip_category_names[c], id, (unsigned)(ms / 1000u),
                         (unsigned)(ms % 1000u / 10u), (unsigned)info.size, st == STORE_OK ? "ok" : "DAMAGED", h.label);
            count++;
            if (st != STORE_OK) bad++;
        }
        dir_close(&d);
    }
    console_line("%u clips, %u damaged", count, bad);
    ok();
}

static void cmd_verify(int argc, char **argv)
{
    set_report_t r;
    const bool full = argc == 2 && !strcmp(argv[1], "full");
    if (argc > 1 && !full) { error("usage: verify [full]"); return; }
    if (!need_fs()) return;
    const store_status_t st = storage_check_set(full, true, &r);
    if (st != STORE_OK) {
        error(st == STORE_NOT_FOUND ? "no manifest" : st == STORE_BAD ? "the manifest is damaged" : "filesystem error");
        return;
    }
    if (set_complete(&r))
        console_line("set %08x, %u clips, complete%s", (unsigned)r.set, r.clips, full ? ", all audio checked" : "");
    else
        console_line("set %08x, %u clips, INCOMPLETE: %u missing, %u other version, %u damaged, %u not in the set",
                     (unsigned)r.set, r.clips, r.missing, r.other, r.damaged, r.extra);
    ok();
}

static void cmd_rm(int argc, char **argv)
{
    uint32_t id;
    if (!need_fs()) return;
    const int c = argc == 3 ? shell_category(argv[1]) : -1;
    if (c < 0 || !parse_number(argv[2], 65535, &id)) { error("usage: rm area|zone|alarm NUMBER"); return; }
    storage_lock(UINT32_MAX);
    const store_status_t st = clip_remove(&store, (uint8_t)c, (uint16_t)id);
    storage_unlock();
    if (st == STORE_OK) ok();
    else error(st == STORE_NOT_FOUND ? "no such clip" : st == STORE_IN_USE ? "clips are in use" : "filesystem error");
}

/* ---- filesystem ---- */

static void cmd_cd(int argc, char **argv)
{
    char path[PATH_SIZE];
    struct lfs_info info;
    if (!need_fs()) return;
    if (argc > 2 || !resolve(path, argc == 2 ? argv[1] : "/")) { error("usage: cd [folder]"); return; }
    storage_lock(UINT32_MAX);
    int r = lfs_stat(&store.lfs, path, &info);
    storage_unlock();
    if (r == 0 && info.type != LFS_TYPE_DIR) r = LFS_ERR_NOTDIR;
    if (r) { error(lfs_error(r)); return; }
    strcpy(shell_cwd, path);
    ok();
}

static void cmd_pwd(int argc, char **argv) { (void)argc; (void)argv; console_line("%s", shell_cwd); ok(); }

static void cmd_ls(int argc, char **argv)
{
    char path[PATH_SIZE];
    lfs_dir_t d;
    struct lfs_info info;
    if (!need_fs()) return;
    if (argc > 2 || !resolve(path, argc == 2 ? argv[1] : ".")) { error("usage: ls [path]"); return; }
    int r = dir_open(&d, path);
    if (r == LFS_ERR_NOTDIR) {                                /* a single file */
        storage_lock(UINT32_MAX);
        r = lfs_stat(&store.lfs, path, &info);
        storage_unlock();
        if (r == 0) { console_line("%8u  %s", (unsigned)info.size, info.name); ok(); return; }
    }
    if (r) { error(lfs_error(r)); return; }
    while ((r = dir_next(&d, &info)) > 0) {
        if (info.type == LFS_TYPE_DIR) console_line("     dir  %s/", info.name);
        else console_line("%8u  %s", (unsigned)info.size, info.name);
    }
    dir_close(&d);
    if (r < 0) error(lfs_error(r)); else ok();
}

typedef struct { unsigned files, folders; uint32_t bytes; } totals_t;

static int tree(char *path, int depth, totals_t *t)
{
    lfs_dir_t d;
    struct lfs_info info;
    const size_t len = strlen(path);
    int r = dir_open(&d, path);
    if (r) return r;
    while ((r = dir_next(&d, &info)) > 0) {
        if (info.type == LFS_TYPE_REG) {
            console_line("%*s%-*s %8u", depth * 2, "", 28 - depth * 2, info.name, (unsigned)info.size);
            t->files++;
            t->bytes += info.size;
            continue;
        }
        console_line("%*s%s/", depth * 2, "", info.name);
        t->folders++;
        if (depth >= 8 || len + strlen(info.name) + 2 > PATH_SIZE) { console_line("%*s...", depth * 2 + 2, ""); continue; }
        snprintf(path + len, PATH_SIZE - len, "%s%s", path[len - 1] == '/' ? "" : "/", info.name);
        r = tree(path, depth + 1, t);
        path[len] = 0;
        if (r < 0) break;
    }
    dir_close(&d);
    return r;
}

static void cmd_tree(int argc, char **argv)
{
    char path[PATH_SIZE];
    totals_t t = { 0, 0, 0 };
    if (!need_fs()) return;
    if (argc > 2 || !resolve(path, argc == 2 ? argv[1] : ".")) { error("usage: tree [folder]"); return; }
    console_line("%s", path);
    const int r = tree(path, 1, &t);
    if (r < 0) { error(lfs_error(r)); return; }
    console_line("%u folders, %u files, %u bytes", t.folders, t.files, (unsigned)t.bytes);
    ok();
}

static void cmd_df(int argc, char **argv)
{
    uint32_t used = 0;
    const uint32_t blocks = CLIP_PART_SIZE / FLASH_SECTOR_SIZE;
    (void)argc; (void)argv;
    if (!need_fs()) return;
    storage_lock(UINT32_MAX);
    const store_status_t st = clip_store_used_blocks(&store, &used);
    storage_unlock();
    if (st != STORE_OK) { error("filesystem error"); return; }
    console_line("%u of %u blocks used (%u%%), %u kB free", (unsigned)used, (unsigned)blocks, (unsigned)(used * 100u / blocks),
                 (unsigned)((blocks - used) * 4u));
    ok();
}

/* One file at a time, opened by the shell only. Returns bytes read or a littlefs error. */
static lfs_ssize_t read_at(const char *path, uint32_t offset, void *buf, uint32_t len, uint32_t *size)
{
    static uint8_t cache[CLIP_CACHE_SIZE];
    static lfs_file_t f;
    static struct lfs_file_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.buffer = cache;
    storage_lock(UINT32_MAX);
    lfs_ssize_t n = lfs_file_opencfg(&store.lfs, &f, path, LFS_O_RDONLY, &cfg);
    if (n == 0) {
        *size = (uint32_t)lfs_file_size(&store.lfs, &f);
        n = lfs_file_seek(&store.lfs, &f, (lfs_soff_t)offset, LFS_SEEK_SET);
        if (n >= 0) n = lfs_file_read(&store.lfs, &f, buf, len);
        (void)lfs_file_close(&store.lfs, &f);
    }
    storage_unlock();
    return n;
}

/* A path, or "zone 1" for a clip. */
static bool file_argument(char path[PATH_SIZE], int argc, char **argv)
{
    char clip[CLIP_PATH_SIZE + 1] = "/";
    uint32_t id;
    if (argc == 2) return resolve(path, argv[1]);
    const int c = argc == 3 ? shell_category(argv[1]) : -1;
    if (c < 0 || !parse_number(argv[2], 65535, &id)) return false;
    (void)clip_path(clip + 1, (uint8_t)c, (uint16_t)id);
    return resolve(path, clip);
}

static void show_clip_header(clip_header_t *h)
{
    h->label[CLIP_LABEL_SIZE - 1] = 0;
    console_line("\"%s\"", h->label);
    console_line("version %u, codec %s, %u frames = %u.%02u s", h->version,
                 h->codec_id == CODEC_IMA_ADPCM ? "IMA ADPCM" : h->codec_id == CODEC_PCM16 ? "PCM" : "unknown",
                 (unsigned)h->frame_count, (unsigned)(h->frame_count / 50u), (unsigned)(h->frame_count % 50u * 2u));
    console_line("gap after %u ms, crc %08x", h->gap_after_ms, (unsigned)h->crc32);
}

typedef union { uint32_t magic; clip_header_t clip; manifest_header_t manifest; } file_start_t;

/* Reads the start of a file and shows it if it is one of ours. Returns false after an error. */
static bool show_start(const char *path, file_start_t *f, uint32_t *size, bool *known)
{
    memset(f, 0, sizeof *f);
    const lfs_ssize_t n = read_at(path, 0, f, sizeof *f, size);
    if (n < 0) { error(lfs_error(n)); return false; }
    console_line("%s, %u bytes", path, (unsigned)*size);
    *known = true;
    if (n >= (lfs_ssize_t)sizeof f->manifest && f->magic == MANIFEST_MAGIC)
        console_line("manifest, version %u, set %08x, %u clips", f->manifest.version, (unsigned)f->manifest.crc32, f->manifest.count);
    else if (n == (lfs_ssize_t)sizeof f->clip && f->magic == CLIP_MAGIC)
        show_clip_header(&f->clip);
    else
        *known = false;
    return true;
}

static void cmd_info(int argc, char **argv)
{
    char path[PATH_SIZE];
    file_start_t f;
    uint32_t size = 0;
    bool known;
    if (!need_fs()) return;
    if (!file_argument(path, argc, argv)) { error("usage: info FILE | info area|zone|alarm NUMBER"); return; }
    if (!show_start(path, &f, &size, &known)) return;
    if (!known) console_line("not a voice clip");
    ok();
}

/* Text is shown as it is. Any other byte would upset the terminal, so it is never sent. */
static bool is_text(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if ((uint8_t)s[i] == 127 || ((uint8_t)s[i] < 32 && s[i] != '\n' && s[i] != '\r' && s[i] != '\t')) return false;
    return true;
}

static void cat_text(const char *path, uint32_t size)
{
    char buf[97];
    size_t have = 0;                                         /* bytes read but not yet shown */
    for (uint32_t at = 0; at < size || have; ) {
        uint32_t ignored;
        const lfs_ssize_t n = at < size ? read_at(path, at, buf + have, (uint32_t)(sizeof buf - have), &ignored) : 0;
        if (n < 0) { error(lfs_error(n)); return; }
        if (!is_text(buf + have, (size_t)n)) { error("not a text file, see hexdump"); return; }
        at = n ? at + (uint32_t)n : size;
        have += (size_t)n;

        const char *end = memchr(buf, '\n', have);
        size_t line = end ? (size_t)(end - buf) : have;
        if (!end && at < size) {                             /* a long line: keep its last character for the next part */
            do line--; while (line > 1 && ((uint8_t)buf[line] & 0xC0) == 0x80);
        }
        const size_t used = line + (end != NULL);
        console_line("%.*s", (int)(line && buf[line - 1] == '\r' ? line - 1 : line), buf);
        memmove(buf, buf + used, have - used);
        have -= used;
    }
    ok();
}

static void cmd_cat(int argc, char **argv)
{
    char path[PATH_SIZE];
    file_start_t f;
    uint32_t size = 0;
    if (!need_fs()) return;
    if (!file_argument(path, argc, argv)) { error("usage: cat FILE | cat area|zone|alarm NUMBER"); return; }
    const lfs_ssize_t n = read_at(path, 0, &f, sizeof f, &size);
    if (n < 0) { error(lfs_error(n)); return; }
    if (n < (lfs_ssize_t)sizeof f.manifest || (f.magic != MANIFEST_MAGIC && f.magic != CLIP_MAGIC)) { cat_text(path, size); return; }

    bool known;
    if (!show_start(path, &f, &size, &known)) return;
    const uint16_t count = known && f.magic == MANIFEST_MAGIC ? f.manifest.count : 0;
    for (uint16_t i = 0; i < count; i++) {
        manifest_entry_t e;
        if (read_at(path, (uint32_t)(sizeof(manifest_header_t) + i * sizeof e), &e, sizeof e, &size) != (lfs_ssize_t)sizeof e) break;
        console_line("%-5s %3u  %7u bytes  crc %08x", e.category < CLIP_CATEGORIES ? clip_category_names[e.category] : "?", e.id,
                     (unsigned)e.size, (unsigned)e.crc32);
    }
    ok();
}

static void cmd_hexdump(int argc, char **argv)
{
    char path[PATH_SIZE];
    uint32_t offset = 0, len = 128, size = 0;
    if (!need_fs()) return;
    if (argc < 2 || argc > 4 || !resolve(path, argv[1]) || (argc > 2 && !parse_number(argv[2], INT32_MAX, &offset)) ||
        (argc > 3 && !parse_number(argv[3], 4096, &len))) {
        error("usage: hexdump FILE [offset] [length up to 4096]");
        return;
    }
    while (len) {
        uint8_t b[16];
        char text[80];
        const lfs_ssize_t n = read_at(path, offset, b, len < 16 ? len : 16, &size);
        if (n < 0) { error(lfs_error(n)); return; }
        if (n == 0) break;
        int at = snprintf(text, sizeof text, "%08x ", (unsigned)offset);
        for (int i = 0; i < 16; i++)
            at += i < n ? snprintf(text + at, sizeof text - (size_t)at, " %02x", b[i])
                        : snprintf(text + at, sizeof text - (size_t)at, "   ");
        text[at++] = ' ';
        text[at++] = ' ';
        for (int i = 0; i < n; i++) text[at++] = b[i] >= 32 && b[i] < 127 ? (char)b[i] : '.';
        text[at] = 0;
        console_line("%s", text);
        offset += (uint32_t)n;
        len -= (uint32_t)n;
    }
    ok();
}

/* ---- system ---- */

static void cmd_stats(int argc, char **argv)
{
    static TaskStatus_t t[12];
    static const char *const states[] = { "running", "ready", "blocked", "suspended", "deleted" };
    (void)argc; (void)argv;
    const call_status_t s = call_status();
    const uint32_t up = uptime_ms();
    console_line("up %u.%u s, %u calls, %u messages played to the end", (unsigned)(up / 1000u), (unsigned)(up / 100u % 10u),
                 (unsigned)s.made, (unsigned)s.played);
    console_line("flash: %u reads (%u kB), %u programs, %u erases", (unsigned)flash_sim_stats.reads,
                 (unsigned)(flash_sim_stats.read_bytes / 1000u), (unsigned)flash_sim_stats.programs,
                 (unsigned)flash_sim_stats.erases);
    console_line("FreeRTOS heap: %u of %u bytes free", (unsigned)xPortGetFreeHeapSize(), (unsigned)configTOTAL_HEAP_SIZE);
    const UBaseType_t n = uxTaskGetSystemState(t, sizeof t / sizeof *t, NULL);
    for (UBaseType_t i = 0; i < n; i++)
        console_line("  %-10s priority %u  %s", t[i].pcTaskName, (unsigned)t[i].uxCurrentPriority,
                     t[i].eCurrentState <= eDeleted ? states[t[i].eCurrentState] : "?");
    ok();
}

static void cmd_help(int argc, char **argv);
static void cmd_sim(int argc, char **argv) { sim_command(argc, argv); }

static const struct { const char *name, *args, *help; void (*fn)(int, char **); } commands[] = {
    { "call",    "AREA ZONE ALARM", "call and say three clips, e.g. call 1 2 1", cmd_call },
    { "hangup",  "",               "end the call", cmd_hangup },
    { "status",  "",               "what the device is doing", cmd_status },
    { "set",     "[name value]",   "repeats, lead-in, repeat-gap, pace", cmd_set },
    { "module",  "[restart]",      "SIM, network, signal and audio of the module", cmd_module },
    { "pin",     "1234",           "unlock the SIM", cmd_pin },
    { "at",      "AT+CSQ | log on", "send an AT command, or show all AT traffic", cmd_at },
    { "list",    "",               "all voice clips, with a CRC check", cmd_list },
    { "verify",  "[full]",         "compare the clips with the manifest; full reads all audio", cmd_verify },
    { "rm",      "zone 4",            "delete a clip", cmd_rm },
    { "ls",      "[path]",         "list a folder", cmd_ls },
    { "cd",      "[folder]",       "change folder", cmd_cd },
    { "pwd",     "",               "current folder", cmd_pwd },
    { "tree",    "[folder]",       "walk the filesystem", cmd_tree },
    { "info",    "FILE | zone 1",     "show a clip's header", cmd_info },
    { "cat",     "FILE | zone 1",  "read a file: text, the manifest or a clip's header", cmd_cat },
    { "hexdump", "FILE [off] [n]", "show raw file contents", cmd_hexdump },
    { "df",      "",               "space used", cmd_df },
    { "stats",   "",               "tasks, flash and heap", cmd_stats },
    { "sim",     "...",            "simulator-only tricks, see 'sim help'", cmd_sim },
    { "help",    "",               "this text", cmd_help },
};

static void cmd_help(int argc, char **argv)
{
    (void)argc; (void)argv;
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++)
        console_line("  %-8s %-16s %s", commands[i].name, commands[i].args, commands[i].help);
    ok();
}

/* ---- tab completion ---- */

static void offer(completion_t *c, const char *text, const char *shown, const char *note, char suffix)
{
    if (strncmp(text, c->word, strlen(c->word))) return;
    if (c->count++ == 0) {
        snprintf(c->common, sizeof c->common, "%s", text);
    } else {
        size_t n = 0;
        while (c->common[n] && c->common[n] == text[n]) n++;
        c->common[n] = 0;
    }
    c->suffix = suffix;
    if (c->list && c->count <= 40) console_line("  %-18s %s", shown, note);
    if (c->list && c->count == 41) console_line("  ...");
}

static void offer_words(completion_t *c, const char *const *words, size_t n)
{
    for (size_t i = 0; i < n; i++) offer(c, words[i], words[i], "", ' ');
}

/* The numbers of the stored clips, with what each one says. */
static void offer_clips(completion_t *c, int category)
{
    static clip_reader_t r;
    char path[16], number[8], label[CLIP_LABEL_SIZE] = "";
    lfs_dir_t d;
    struct lfs_info info;
    if (category < 0 || !store.mounted) return;
    snprintf(path, sizeof path, "/audio/%s", clip_category_names[category]);
    if (dir_open(&d, path)) return;
    while (dir_next(&d, &info) > 0) {
        uint16_t id;
        if (info.type != LFS_TYPE_REG || !clip_parse_name(info.name, &id)) continue;
        if (c->list) {
            storage_lock(UINT32_MAX);
            const bool ok_ = clip_open(&store, &r, (uint8_t)category, id) == STORE_OK;
            snprintf(label, sizeof label, "%s", ok_ ? r.hdr.label : "(damaged)");
            clip_close(&store, &r);
            storage_unlock();
        }
        snprintf(number, sizeof number, "%u", id);
        offer(c, number, number, label, ' ');
    }
    dir_close(&d);
}

static void offer_paths(completion_t *c, bool folders_only)
{
    char folder[PATH_SIZE], path[PATH_SIZE], text[PATH_SIZE + CLIP_NAME_MAX + 2], shown[CLIP_NAME_MAX + 2];
    lfs_dir_t d;
    struct lfs_info info;
    const char *slash = strrchr(c->word, '/');
    const int n = slash ? (int)(slash - c->word) + 1 : 0;    /* keep the folder as it was typed */
    if (!store.mounted || n >= (int)sizeof folder) return;
    snprintf(folder, sizeof folder, "%.*s", n, c->word);
    if (!resolve(path, n ? folder : ".") || dir_open(&d, path)) return;
    while (dir_next(&d, &info) > 0) {
        const bool is_dir = info.type == LFS_TYPE_DIR;
        if (folders_only && !is_dir) continue;
        snprintf(text, sizeof text, "%s%.*s", folder, (int)CLIP_NAME_MAX, info.name);
        snprintf(shown, sizeof shown, "%.*s%s", (int)CLIP_NAME_MAX, info.name, is_dir ? "/" : "");
        offer(c, text, shown, "", is_dir ? '/' : ' ');
    }
    dir_close(&d);
}

void shell_complete(const char *line, completion_t *c)
{
    static const char *const settings[] = { "repeats", "lead-in", "repeat-gap", "pace" };
    static const char *const paces[] = { "module", "timer" };
    static const char *const timings[] = { "typical", "worst", "off" };
    static char copy[160];
    char *argv[MAX_ARGS + 1], *save = NULL;
    int argc = 0;

    c->word = strrchr(line, ' ');
    c->word = c->word ? c->word + 1 : line;
    snprintf(copy, sizeof copy, "%.*s", (int)(c->word - line), line);            /* the words before it */
    for (char *p = strtok_r(copy, " ", &save); p && argc <= MAX_ARGS; p = strtok_r(NULL, " ", &save)) argv[argc++] = p;

    if (argc == 0) {
        for (size_t i = 0; i < sizeof commands / sizeof *commands; i++)
            offer(c, commands[i].name, commands[i].name, commands[i].help, ' ');
        return;
    }
    const char *cmd = argv[0];
    if (!strcmp(cmd, "call")) {
        if (argc <= CLIP_CATEGORIES) offer_clips(c, argc - 1);
    } else if (!strcmp(cmd, "cd") || !strcmp(cmd, "tree")) {
        if (argc == 1) offer_paths(c, true);
    } else if (!strcmp(cmd, "ls") || !strcmp(cmd, "hexdump")) {
        if (argc == 1) offer_paths(c, false);
    } else if (!strcmp(cmd, "rm") || !strcmp(cmd, "info") || !strcmp(cmd, "cat")) {
        if (argc == 1) offer_words(c, clip_category_names, CLIP_CATEGORIES);
        if (argc == 1 && *cmd != 'r') offer_paths(c, false);
        if (argc == 2) offer_clips(c, shell_category(argv[1]));
    } else if (!strcmp(cmd, "verify")) {
        if (argc == 1) offer(c, "full", "full", "", ' ');
    } else if (!strcmp(cmd, "set")) {
        if (argc == 1) offer_words(c, settings, sizeof settings / sizeof *settings);
        else if (!strcmp(argv[1], "pace") && argc == 2) offer_words(c, paces, 2);
    } else if (!strcmp(cmd, "module")) {
        if (argc == 1) offer(c, "restart", "restart", "", ' ');
    } else if (!strcmp(cmd, "sim")) {
        if (argc == 1) offer_words(c, sim_names, sim_name_count);
        else if (!strcmp(argv[1], "timing") && argc == 2) offer_words(c, timings, sizeof timings / sizeof *timings);
        else if (!strcmp(argv[1], "corrupt") && argc == 2) offer_words(c, clip_category_names, CLIP_CATEGORIES);
        else if (!strcmp(argv[1], "corrupt") && argc == 3) offer_clips(c, shell_category(argv[2]));
    }
}

void shell_task(void *arg)
{
    static char line[160];
    (void)arg;
    while (console_read(line, sizeof line)) {
        char *argv[MAX_ARGS + 1], *save = NULL;
        int argc = 0;
        for (char *p = strtok_r(line, " \t", &save); p && argc <= MAX_ARGS; p = strtok_r(NULL, " \t", &save)) argv[argc++] = p;
        if (argc == 0 || argv[0][0] == '#') continue;
        if (argc > MAX_ARGS) { error("too many arguments"); continue; }
        size_t i = 0;
        while (i < sizeof commands / sizeof *commands && strcmp(argv[0], commands[i].name)) i++;
        if (i < sizeof commands / sizeof *commands) commands[i].fn(argc, argv);
        else error("unknown command, try 'help'");
    }
    device_exit(0);
}
