/*
 * PSP Downloader - fetch games from the psp-manager web server over Wi-Fi.
 *
 * Reads config.txt next to its EBOOT.PBP, joins a saved Wi-Fi profile, lists
 * the games in the server's GAMES/ folder and downloads them file by file into
 * <root>/PSP/GAME/<folder>/. Unfinished files are kept as *.part and resumed.
 */
#include <pspkernel.h>
#include <pspdebug.h>
#include <pspctrl.h>
#include <pspdisplay.h>
#include <psputility.h>
#include <pspnet.h>
#include <pspnet_inet.h>
#include <pspnet_apctl.h>
#include <pspnet_resolver.h>
#include <psppower.h>
#include <psprtc.h>
#include <pspwlan.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

PSP_MODULE_INFO("PSPDownloader", PSP_MODULE_USER, 1, 0);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-1024);

#define COLS 60
#define ROWS 34
#define WHITE 0xFFFFFFFF
#define GREY 0xFF909090
#define GREEN 0xFF40E040
#define YELLOW 0xFF40E0FF
#define RED 0xFF4040FF
#define CYAN 0xFFE0E040

#define LIST_MAX (512 * 1024)   /* max size of a text listing from the server */
#define NET_BUF (64 * 1024)
#define WRITE_BUF (512 * 1024)

/* ------------------------------------------------------------------ config */

static char cfg_server[128] = "192.168.1.10";
static char cfg_host[128] = "";          /* Host header, if different from server */
static int cfg_port = 8080;
static char cfg_password[128] = "";
static int cfg_profile = 0;              /* 0 = ask */
static char cfg_root[16] = "ms0:";       /* ef0: on PSP Go internal storage */
static char app_dir[256] = "ms0:/PSP/GAME/PSPDL";

static void trim(char *s)
{
    char *e = s + strlen(s);
    while (e > s && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t'))
        *--e = 0;
}

static int load_config(void)
{
    char path[300], line[256];
    snprintf(path, sizeof path, "%s/config.txt", app_dir);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    while (fgets(line, sizeof line, f)) {
        trim(line);
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq)
            continue;
        *eq = 0;
        char *key = line, *val = eq + 1;
        while (*val == ' ')
            val++;
        trim(key);
        if (!strcmp(key, "server"))
            snprintf(cfg_server, sizeof cfg_server, "%s", val);
        else if (!strcmp(key, "host"))
            snprintf(cfg_host, sizeof cfg_host, "%s", val);
        else if (!strcmp(key, "port"))
            cfg_port = atoi(val);
        else if (!strcmp(key, "password"))
            snprintf(cfg_password, sizeof cfg_password, "%s", val);
        else if (!strcmp(key, "profile"))
            cfg_profile = atoi(val);
        else if (!strcmp(key, "root"))
            snprintf(cfg_root, sizeof cfg_root, "%s", val);
    }
    fclose(f);
    return 1;
}

/* -------------------------------------------------------------- exit / ui */

static int exit_callback(int a, int b, void *c)
{
    sceKernelExitGame();
    return 0;
}

static int callback_thread(SceSize args, void *argp)
{
    int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, NULL);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}

static void setup_callbacks(void)
{
    int th = sceKernelCreateThread("update_thread", callback_thread, 0x11, 0xFA0, 0, 0);
    if (th >= 0)
        sceKernelStartThread(th, 0, 0);
}

/* Print one full screen row (padded, so old text is overwritten). */
static void row(int y, u32 color, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    buf[COLS] = 0;
    int n = strlen(buf);
    memset(buf + n, ' ', COLS - n);
    buf[COLS] = 0;
    pspDebugScreenSetXY(0, y);
    pspDebugScreenSetTextColor(color);
    pspDebugScreenPuts(buf);
}

static void clear_rows(int from, int to)
{
    for (int y = from; y <= to; y++)
        row(y, WHITE, "");
}

static void header(const char *title)
{
    pspDebugScreenClear();
    row(0, CYAN, " PSP Downloader  -  %s", title);
    row(1, GREY, "------------------------------------------------------------");
}

static u32 old_buttons;

/* Buttons newly pressed since the last call. */
static u32 pressed(void)
{
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(&pad, 1);
    u32 now = pad.Buttons & ~old_buttons;
    old_buttons = pad.Buttons;
    return now;
}

static u32 wait_button(u32 mask)
{
    for (;;) {
        sceDisplayWaitVblankStart();
        u32 b = pressed() & mask;
        if (b)
            return b;
    }
}

static void fatal(const char *msg)
{
    row(ROWS - 3, RED, " %s", msg);
    row(ROWS - 1, GREY, " Press X to exit");
    wait_button(PSP_CTRL_CROSS);
    sceKernelExitGame();
}

static void human_size(char *out, size_t n, long long bytes)
{
    if (bytes >= 1024LL * 1024 * 1024)
        snprintf(out, n, "%.2f GB", bytes / 1073741824.0);
    else if (bytes >= 1024 * 1024)
        snprintf(out, n, "%.1f MB", bytes / 1048576.0);
    else
        snprintf(out, n, "%lld KB", bytes / 1024);
}

/* ---------------------------------------------------------------- network */

static struct in_addr server_addr;

static void net_init(void)
{
    sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
    sceUtilityLoadNetModule(PSP_NET_MODULE_INET);
    sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024);
    sceNetInetInit();
    sceNetApctlInit(0x8000, 48);
    sceNetResolverInit();
}

static int pick_profile(void)
{
    int ids[10], count = 0, sel = 0;
    char names[10][64];
    for (int i = 1; i <= 10; i++) {
        netData data;
        if (sceUtilityCheckNetParam(i) != 0)
            continue;
        sceUtilityGetNetParam(i, PSP_NETPARAM_NAME, &data);
        ids[count] = i;
        snprintf(names[count], sizeof names[count], "%s", data.asString);
        count++;
    }
    if (count == 0)
        fatal("No Wi-Fi profiles. Add one in Settings > Network Settings.");
    if (cfg_profile > 0)
        return cfg_profile;
    if (count == 1)
        return ids[0];

    header("Wi-Fi connection");
    row(3, WHITE, " Choose the network profile:");
    for (;;) {
        for (int i = 0; i < count; i++)
            row(5 + i, i == sel ? YELLOW : WHITE, " %s %d. %s", i == sel ? ">" : " ", ids[i], names[i]);
        row(ROWS - 1, GREY, " X: connect   UP/DOWN: choose");
        u32 b = wait_button(PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_CROSS);
        if (b & PSP_CTRL_UP)
            sel = (sel + count - 1) % count;
        if (b & PSP_CTRL_DOWN)
            sel = (sel + 1) % count;
        if (b & PSP_CTRL_CROSS)
            return ids[sel];
    }
}

static void wifi_connect(void)
{
    int profile = pick_profile();
    header("Wi-Fi connection");
    if (!sceWlanGetSwitchState())
        row(3, YELLOW, " Turn on the Wi-Fi switch on the side of the PSP...");
    while (!sceWlanGetSwitchState())
        sceKernelDelayThread(200 * 1000);

    row(3, WHITE, " Connecting with profile %d...", profile);
    if (sceNetApctlConnect(profile) != 0)
        fatal("sceNetApctlConnect failed.");

    int last = -1;
    for (int tries = 0; tries < 600; tries++) { /* 30 s */
        int state;
        if (sceNetApctlGetState(&state) != 0)
            break;
        if (state != last)
            row(4, GREY, " state %d / 4", state);
        if (state == PSP_NET_APCTL_STATE_GOT_IP) {
            union SceNetApctlInfo info;
            if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &info) == 0)
                row(4, GREEN, " Connected, PSP IP %s", info.ip);
            goto resolve;
        }
        if (state == PSP_NET_APCTL_STATE_DISCONNECTED && last > 0)
            fatal("Wi-Fi connection failed. Check the profile and access point.");
        last = state;
        sceKernelDelayThread(50 * 1000);
    }
    fatal("Wi-Fi connection timed out.");

resolve:
    if (inet_aton(cfg_server, &server_addr))
        return;
    row(5, WHITE, " Resolving %s...", cfg_server);
    int rid;
    char rbuf[1024];
    if (sceNetResolverCreate(&rid, rbuf, sizeof rbuf) < 0 ||
        sceNetResolverStartNtoA(rid, cfg_server, &server_addr, 2, 3) < 0)
        fatal("Cannot resolve server name, use an IP address in config.txt.");
    sceNetResolverDelete(rid);
}

/* ------------------------------------------------------------------- http */

typedef struct {
    int fd;
    char buf[4096];
    int pos, len;          /* body bytes already read together with headers */
    int status;
    long long length;      /* Content-Length, -1 if missing */
} Http;

static void base64(const char *in, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int n = strlen(in), i, o = 0;
    for (i = 0; i + 2 < n; i += 3) {
        unsigned v = (unsigned char)in[i] << 16 | (unsigned char)in[i + 1] << 8 | (unsigned char)in[i + 2];
        out[o++] = t[v >> 18]; out[o++] = t[(v >> 12) & 63]; out[o++] = t[(v >> 6) & 63]; out[o++] = t[v & 63];
    }
    if (n - i == 1) {
        unsigned v = (unsigned char)in[i] << 16;
        out[o++] = t[v >> 18]; out[o++] = t[(v >> 12) & 63]; out[o++] = '='; out[o++] = '=';
    } else if (n - i == 2) {
        unsigned v = (unsigned char)in[i] << 16 | (unsigned char)in[i + 1] << 8;
        out[o++] = t[v >> 18]; out[o++] = t[(v >> 12) & 63]; out[o++] = t[(v >> 6) & 63]; out[o++] = '=';
    }
    out[o] = 0;
}

static void url_encode(const char *in, char *out, size_t n)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < n; in++) {
        unsigned char c = *in;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            out[o++] = c;
        } else {
            out[o++] = '%'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 15];
        }
    }
    out[o] = 0;
}

/* Send a GET and read the response headers. Returns 0 on success. */
static int http_get(Http *h, const char *path, long long offset)
{
    char req[1200], auth[200] = "", userpass[140], enc[300];
    memset(h, 0, sizeof *h);
    h->length = -1;

    h->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (h->fd < 0)
        return -1;
    int rcvbuf = NET_BUF;
    setsockopt(h->fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(cfg_port);
    sa.sin_addr = server_addr;
    if (connect(h->fd, (struct sockaddr *)&sa, sizeof sa) < 0)
        goto fail;

    if (cfg_password[0]) {
        snprintf(userpass, sizeof userpass, "psp:%s", cfg_password);
        base64(userpass, enc);
        snprintf(auth, sizeof auth, "Authorization: Basic %s\r\n", enc);
    }
    char range[64] = "";
    if (offset > 0)
        snprintf(range, sizeof range, "Range: bytes=%lld-\r\n", offset);
    int n = snprintf(req, sizeof req,
                     "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: PSPDownloader/1.0\r\n%s%s\r\n",
                     path, cfg_host[0] ? cfg_host : cfg_server, auth, range);
    if (n >= (int)sizeof req || send(h->fd, req, n, 0) != n)
        goto fail;

    /* read until the blank line that ends the headers */
    char *end = NULL;
    while (!end) {
        if (h->len >= (int)sizeof h->buf - 1)
            goto fail;
        int r = recv(h->fd, h->buf + h->len, sizeof h->buf - 1 - h->len, 0);
        if (r <= 0)
            goto fail;
        h->len += r;
        h->buf[h->len] = 0;
        end = strstr(h->buf, "\r\n\r\n");
    }
    *end = 0;
    if (sscanf(h->buf, "HTTP/%*s %d", &h->status) != 1)
        goto fail;
    for (char *line = strstr(h->buf, "\r\n"); line; line = strstr(line + 2, "\r\n")) {
        if (!strncasecmp(line + 2, "Content-Length:", 15))
            h->length = atoll(line + 17);
    }
    h->pos = end + 4 - h->buf;
    return 0;
fail:
    close(h->fd);
    h->fd = -1;
    return -1;
}

static int http_read(Http *h, void *dst, int n)
{
    if (h->pos < h->len) {
        int c = h->len - h->pos;
        if (c > n)
            c = n;
        memcpy(dst, h->buf + h->pos, c);
        h->pos += c;
        return c;
    }
    return recv(h->fd, dst, n, 0);
}

static void http_close(Http *h)
{
    if (h->fd >= 0)
        close(h->fd);
    h->fd = -1;
}

/* GET a small text resource into a malloc'd, 0-terminated buffer. */
static char *http_text(const char *path, int *status)
{
    Http h;
    *status = 0;
    if (http_get(&h, path, 0) < 0)
        return NULL;
    *status = h.status;
    char *out = malloc(LIST_MAX + 1);
    int len = 0, r;
    while (out && len < LIST_MAX && (r = http_read(&h, out + len, LIST_MAX - len)) > 0)
        len += r;
    http_close(&h);
    if (out)
        out[len] = 0;
    return out;
}

/* ------------------------------------------------------------------ files */

static long long file_size(const char *path)
{
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0)
        return -1;
    return st.st_size;
}

static void mkdirs(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = strchr(tmp, '/') ? strchr(tmp, '/') + 1 : tmp; *p; p++) {
        if (*p == '/') {
            *p = 0;
            sceIoMkdir(tmp, 0777);
            *p = '/';
        }
    }
    sceIoMkdir(tmp, 0777);
}

static long long free_space(void)
{
    struct { u32 max_clusters, free_clusters, unk, sector_size, sectors_per_cluster; } info;
    void *p = &info;
    char dev[16];
    snprintf(dev, sizeof dev, "%s", cfg_root);
    if (sceIoDevctl(dev, 0x02425818, &p, sizeof p, NULL, 0) < 0)
        return -1;
    return (long long)info.free_clusters * info.sector_size * info.sectors_per_cluster;
}

/* ------------------------------------------------------------- game list */

typedef struct {
    char folder[256];
    long long size;
    int installed;
    int marked;
} Game;

static Game *games;
static int game_count;

static int is_installed(const char *folder)
{
    char p[400];
    snprintf(p, sizeof p, "%s/PSP/GAME/%s/EBOOT.PBP", cfg_root, folder);
    return file_size(p) >= 0;
}

static int load_games(void)
{
    int status;
    row(ROWS - 3, WHITE, " Loading game list from %s:%d...", cfg_server, cfg_port);
    char *text = http_text("/psp/games", &status);
    if (!text) {
        row(ROWS - 3, RED, " Cannot reach %s:%d. Is webserver.py running?", cfg_server, cfg_port);
        return -1;
    }
    if (status != 200) {
        free(text);
        row(ROWS - 3, RED, status == 401 ? " Wrong password in config.txt (HTTP 401)."
                                         : " Server answered HTTP %d.", status);
        return -1;
    }
    free(games);
    game_count = 0;
    int cap = 1;
    for (char *c = text; *c; c++)
        cap += *c == '\n';
    games = calloc(cap, sizeof(Game));
    for (char *line = strtok(text, "\n"); line && games; line = strtok(NULL, "\n")) {
        char *tab = strchr(line, '\t');
        if (!tab)
            continue;
        *tab = 0;
        Game *g = &games[game_count++];
        snprintf(g->folder, sizeof g->folder, "%s", line);
        g->size = atoll(tab + 1);
        g->installed = is_installed(g->folder);
    }
    free(text);
    clear_rows(ROWS - 3, ROWS - 3);
    return 0;
}

/* --------------------------------------------------------------- download */

static char *net_buf, *write_buf;

enum { DL_OK, DL_CANCEL, DL_ERROR };

typedef struct {
    const char *folder;
    int index, count;              /* game n of m */
    long long total, done;         /* bytes for the whole game */
    u64 start_tick;
    long long start_done;
} Progress;

static void draw_progress(Progress *p, const char *file, long long fdone, long long fsize)
{
    char a[32], b[32];
    u64 now;
    sceRtcGetCurrentTick(&now);
    double secs = (now - p->start_tick) / 1000000.0;
    double speed = secs > 0.5 ? (p->done - p->start_done) / secs : 0;

    row(3, WHITE, " Game %d of %d:", p->index, p->count);
    row(4, YELLOW, " %s", p->folder);
    row(6, GREY, " File: %s", file);
    row(7, WHITE, " %5.1f %%  (%lld / %lld KB)", fsize ? 100.0 * fdone / fsize : 100.0, fdone / 1024, fsize / 1024);

    double pct = p->total ? 100.0 * p->done / p->total : 100.0;
    int bar = (int)(pct / 100 * 50);
    char line[64];
    memset(line, '#', bar);
    memset(line + bar, '.', 50 - bar);
    line[50] = 0;
    row(9, GREEN, " [%s]", line);
    human_size(a, sizeof a, p->done);
    human_size(b, sizeof b, p->total);
    row(10, WHITE, " %5.1f %%   %s / %s", pct, a, b);
    if (speed > 0) {
        int eta = (int)((p->total - p->done) / speed);
        row(11, WHITE, " %.0f KB/s   about %d:%02d:%02d left", speed / 1024, eta / 3600, eta / 60 % 60, eta % 60);
    } else {
        row(11, WHITE, " measuring speed...");
    }
    row(ROWS - 1, GREY, " O: cancel (finished files are kept, the rest resumes later)");
}

static int download_file(Progress *p, const char *rel, long long size)
{
    char dest[600], part[620], url[900], enc[800], tmp[700];
    snprintf(dest, sizeof dest, "%s/PSP/GAME/%s/%s", cfg_root, p->folder, rel);
    snprintf(part, sizeof part, "%s.part", dest);

    if (file_size(dest) == size) {
        p->done += size;
        return DL_OK;
    }
    /* parent folder of the file */
    snprintf(tmp, sizeof tmp, "%s", dest);
    *strrchr(tmp, '/') = 0;
    mkdirs(tmp);

    long long have = file_size(part);
    if (have < 0 || have > size)
        have = 0;

    snprintf(tmp, sizeof tmp, "%s/%s", p->folder, rel);
    url_encode(tmp, enc, sizeof enc);
    snprintf(url, sizeof url, "/psp/file/%s", enc);

    Http h;
    int ok = 0;
    for (int attempt = 0; attempt < 5 && !ok; attempt++) {
        if (attempt) {
            row(13, RED, " Connection lost, retrying (%d/4)...", attempt);
            sceKernelDelayThread(2 * 1000 * 1000);
            if (pressed() & PSP_CTRL_CIRCLE)
                return DL_CANCEL;
        }
        if (have >= size && size > 0)
            break;
        if (http_get(&h, url, have) < 0)
            continue;
        if (h.status == 200) {
            have = 0;                    /* server ignored Range: start over */
        } else if (h.status != 206) {
            http_close(&h);
            row(13, RED, " Server answered HTTP %d for %s", h.status, rel);
            return DL_ERROR;
        }
        clear_rows(13, 13);

        SceUID fd = sceIoOpen(part, PSP_O_WRONLY | PSP_O_CREAT | (have ? PSP_O_APPEND : PSP_O_TRUNC), 0777);
        if (fd < 0) {
            http_close(&h);
            row(13, RED, " Cannot write %s (0x%08X)", part, fd);
            return DL_ERROR;
        }
        int buffered = 0, cancelled = 0, write_err = 0;
        u64 last_draw = 0, now;
        p->done += have;
        for (;;) {
            int r = http_read(&h, net_buf, NET_BUF);
            if (r <= 0)
                break;
            memcpy(write_buf + buffered, net_buf, r);
            buffered += r;
            have += r;
            p->done += r;
            if (buffered > WRITE_BUF - NET_BUF) {
                if (sceIoWrite(fd, write_buf, buffered) != buffered) { write_err = 1; break; }
                buffered = 0;
            }
            sceRtcGetCurrentTick(&now);
            if (now - last_draw > 300 * 1000) {
                last_draw = now;
                scePowerTick(PSP_POWER_TICK_ALL);   /* no auto sleep / screen off */
                draw_progress(p, rel, have, size);
                if (pressed() & PSP_CTRL_CIRCLE) { cancelled = 1; break; }
            }
        }
        if (buffered && sceIoWrite(fd, write_buf, buffered) != buffered)
            write_err = 1;
        sceIoClose(fd);
        http_close(&h);
        p->done -= have;                  /* re-added below or on the next attempt */
        if (write_err) {
            row(13, RED, " Write failed - Memory Stick full?");
            return DL_ERROR;
        }
        if (cancelled)
            return DL_CANCEL;
        ok = have == size;
    }
    if (!ok && !(have == size)) {
        row(13, RED, " Download of %s failed.", rel);
        return DL_ERROR;
    }
    p->done += size;
    sceIoRemove(dest);
    if (sceIoRename(part, dest) < 0) {
        /* some firmwares want only the new file name */
        const char *slash = strrchr(dest, '/');
        if (sceIoRename(part, slash + 1) < 0) {
            row(13, RED, " Cannot rename %s", part);
            return DL_ERROR;
        }
    }
    return DL_OK;
}

static int download_game(Game *g, int index, int count)
{
    char path[600], enc[600], a[32], b[32];
    int status;
    header("Downloading");

    long long avail = free_space();
    if (avail >= 0 && avail < g->size) {
        human_size(a, sizeof a, g->size);
        human_size(b, sizeof b, avail);
        row(3, RED, " Not enough space for %s", g->folder);
        row(4, RED, " needs %s, only %s free.", a, b);
        row(ROWS - 1, GREY, " Press X");
        wait_button(PSP_CTRL_CROSS);
        return DL_ERROR;
    }

    url_encode(g->folder, enc, sizeof enc);
    snprintf(path, sizeof path, "/psp/files/%s", enc);
    char *list = http_text(path, &status);
    if (!list || status != 200) {
        free(list);
        row(3, RED, " Cannot get the file list (HTTP %d).", status);
        row(ROWS - 1, GREY, " Press X");
        wait_button(PSP_CTRL_CROSS);
        return DL_ERROR;
    }

    Progress p = { .folder = g->folder, .index = index, .count = count, .total = 0 };
    for (char *c = list; *c; ) {               /* total size first */
        char *tab = strchr(c, '\t'), *nl = strchr(c, '\n');
        if (!tab || !nl)
            break;
        p.total += atoll(tab + 1);
        c = nl + 1;
    }
    sceRtcGetCurrentTick(&p.start_tick);

    int result = DL_OK;
    char *save;
    for (char *line = strtok_r(list, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *tab = strchr(line, '\t');
        if (!tab)
            continue;
        *tab = 0;
        if (strstr(line, "..") || line[0] == '/')
            continue;
        p.start_done = p.done;                 /* speed counts only new bytes */
        sceRtcGetCurrentTick(&p.start_tick);
        result = download_file(&p, line, atoll(tab + 1));
        if (result != DL_OK)
            break;
    }
    free(list);
    g->installed = is_installed(g->folder);
    g->marked = 0;

    if (result == DL_ERROR) {
        row(ROWS - 1, GREY, " Press X (run again to resume)");
        wait_button(PSP_CTRL_CROSS);
    }
    return result;
}

/* ---------------------------------------------------------------- browser */

static void browser(void)
{
    int sel = 0, top = 0;
    const int visible = ROWS - 8;
    char sz[32], fr[32];
    int dirty = 1;

    header("Games on server");
    if (load_games() < 0) {
        row(ROWS - 1, GREY, " X: retry   START: exit");
        if (wait_button(PSP_CTRL_CROSS | PSP_CTRL_START) & PSP_CTRL_START)
            sceKernelExitGame();
        return;
    }

    for (;;) {
        if (dirty) {
            long long avail = free_space();
            int marked = 0;
            for (int i = 0; i < game_count; i++)
                marked += games[i].marked;
            human_size(fr, sizeof fr, avail);
            header("Games on server");
            row(2, GREY, " %s:%d   %d games   free on %s %s   marked %d",
                cfg_server, cfg_port, game_count, cfg_root, avail >= 0 ? fr : "?", marked);
            if (game_count == 0)
                row(4, WHITE, " No finished games in GAMES/ on the server yet.");
            if (sel >= game_count)
                sel = game_count ? game_count - 1 : 0;
            if (sel < top)
                top = sel;
            if (sel >= top + visible)
                top = sel - visible + 1;
            for (int i = 0; i < visible; i++) {
                int gi = top + i;
                if (gi >= game_count) {
                    row(4 + i, WHITE, "");
                    continue;
                }
                Game *g = &games[gi];
                human_size(sz, sizeof sz, g->size);
                u32 color = gi == sel ? YELLOW : g->installed ? GREEN : WHITE;
                row(4 + i, color, "%c%c %-44.44s %10s", gi == sel ? '>' : ' ',
                    g->marked ? '*' : g->installed ? '+' : ' ', g->folder, sz);
            }
            row(ROWS - 3, GREY, " + = already on this PSP    * = marked");
            row(ROWS - 2, GREY, " X: download (marked or current)   []: mark   /\\: reload");
            row(ROWS - 1, GREY, " UP/DOWN, L/R: page   START: exit");
            dirty = 0;
        }

        sceDisplayWaitVblankStart();
        u32 b = pressed();
        if (!b || !game_count) {
            if (b & PSP_CTRL_START)
                sceKernelExitGame();
            if (b & PSP_CTRL_TRIANGLE)
                return;
            continue;
        }
        dirty = 1;
        if (b & PSP_CTRL_UP) sel = sel > 0 ? sel - 1 : game_count - 1;
        if (b & PSP_CTRL_DOWN) sel = sel < game_count - 1 ? sel + 1 : 0;
        if (b & (PSP_CTRL_LTRIGGER | PSP_CTRL_LEFT)) sel = sel > visible ? sel - visible : 0;
        if (b & (PSP_CTRL_RTRIGGER | PSP_CTRL_RIGHT)) sel = sel + visible < game_count ? sel + visible : game_count - 1;
        if (b & PSP_CTRL_SQUARE) games[sel].marked ^= 1;
        if (b & PSP_CTRL_TRIANGLE) return;     /* reload list */
        if (b & PSP_CTRL_START) sceKernelExitGame();
        if (b & PSP_CTRL_CROSS) {
            int count = 0, n = 0, res = DL_OK;
            for (int i = 0; i < game_count; i++)
                count += games[i].marked;
            if (count == 0) {
                games[sel].marked = 1;
                count = 1;
            }
            for (int i = 0; i < game_count && res != DL_CANCEL; i++)
                if (games[i].marked)
                    res = download_game(&games[i], ++n, count);
            if (res == DL_OK) {
                header("Done");
                row(3, GREEN, " Download finished. The game is in the XMB under Game > Memory Stick.");
                row(ROWS - 1, GREY, " Press X");
                wait_button(PSP_CTRL_CROSS);
            }
        }
    }
}

int main(int argc, char *argv[])
{
    setup_callbacks();
    pspDebugScreenInit();
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);

    if (argc > 0 && argv[0] && strrchr(argv[0], '/')) {
        snprintf(app_dir, sizeof app_dir, "%s", argv[0]);
        *strrchr(app_dir, '/') = 0;
    }
    header("starting");
    if (!load_config()) {
        row(3, RED, " config.txt not found in");
        row(4, RED, " %s", app_dir);
        fatal("Copy config.txt next to EBOOT.PBP and set server=.");
    }

    net_buf = malloc(NET_BUF);
    write_buf = malloc(WRITE_BUF);
    if (!net_buf || !write_buf)
        fatal("Out of memory.");

    net_init();
    wifi_connect();
    for (;;)
        browser();
    return 0;
}
