/*
 * PSP Downloader - fetch games from the psp-manager web server over Wi-Fi.
 *
 * Reads config.txt next to its EBOOT.PBP, joins a saved Wi-Fi profile, lists
 * the games in the server's GAMES/ folder and downloads them file by file into
 * <root>/PSP/GAME[/<folder>]/<game>/. Files are fetched in 8 MB pieces; an
 * unfinished file is kept as *.part and resumed. Everything that happens is
 * written to pspdl.log next to the EBOOT and can be sent to the server.
 *
 * Instead of Wi-Fi the app can also go online through a PC: pspdl_usb.prx
 * (usbdrv/) makes the PSP a USB device and usbproxy.py on the PC forwards
 * each connection to the server (see "USB tunnel" below).
 */
#include <pspkernel.h>
#include <pspgu.h>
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
#include <pspumd.h>

#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "font.h"
#include "usbdrv/pdusb.h"
#include <kubridge.h>

PSP_MODULE_INFO("PSPDownloader", PSP_MODULE_USER, 2, 0);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU);
/* Fixed heap: the app needs ~2.5 MB. Taking all memory but 1 MB (-1024) left
 * too little for the Wi-Fi modules that sceUtilityLoadModule puts into user
 * memory, so networking failed or the PSP crashed. */
PSP_HEAP_SIZE_KB(8 * 1024);

#define VERSION "2.0"

#define LIST_MAX (512 * 1024)   /* max size of a text listing from the server */
#define NET_BUF (32 * 1024)     /* bytes asked from one recv */
#define WRITE_BUF (512 * 1024)  /* bytes collected before one Memory Stick write */
#define CHUNK (8LL * 1024 * 1024)    /* bytes per request: a drop loses little */
#define STALL_US (10 * 1000 * 1000)  /* no data for this long: reconnect */
#define RETRIES 10              /* reconnects in a row without any progress */
#define PAGE 100                /* games fetched per list request */

static u64 now_us(void)
{
    return sceKernelGetSystemTimeWide();
}

/* Local clock. The SDK type is pspTime in old SDKs and ScePspDateTime (with
 * other field names) in new ones; the layout is the same, so use our own. */
typedef struct {
    u16 year, month, day, hour, minute, second;
    u32 microsecond;
} Clock;

static void get_clock(Clock *c)
{
    memset(c, 0, sizeof *c);
    sceRtcGetCurrentClockLocalTime((void *)c);
}

/* ------------------------------------------------------------------ config */

static char cfg_server[128] = "192.168.1.10";
static char cfg_host[128] = "";          /* Host header, if different from server */
static int cfg_port = 8080;
static char cfg_password[128] = "";
static int cfg_profile = 0;              /* 0 = ask */
static char cfg_root[16] = "ms0:";       /* ef0: on PSP Go internal storage */
static char cfg_dest[64] = "";           /* folder inside PSP/GAME, "" = PSP/GAME */
static int cfg_ask_dest = 1;             /* ask for the folder on every download */
static int cfg_sort = 0;                 /* 0 = name, 1 = size */
static int cfg_netpool = 512;            /* KB for the network stack (sceNetInit) */
static int cfg_rcvbuf = 0;               /* KB socket receive buffer, 0 = PSP default */
static char cfg_mode[8] = "ask";         /* config.txt mode=: ask, wifi or usb */
static int last_mode = 0;                /* settings.txt: 0 = Wi-Fi, 1 = USB (menu default) */
static int use_usb = 0;                  /* this session goes through usbproxy on a PC */
static char app_dir[256] = "ms0:/PSP/GAME/PSPDL";

static void trim(char *s)
{
    char *e = s + strlen(s);
    while (e > s && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t'))
        *--e = 0;
}

/* key=value lines; used for config.txt and for settings.txt (app choices) */
static void read_settings(const char *name, int is_config)
{
    char path[300], line[256];
    snprintf(path, sizeof path, "%s/%s", app_dir, name);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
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
        if (is_config && !strcmp(key, "server"))
            snprintf(cfg_server, sizeof cfg_server, "%s", val);
        else if (is_config && !strcmp(key, "host"))
            snprintf(cfg_host, sizeof cfg_host, "%s", val);
        else if (is_config && !strcmp(key, "port"))
            cfg_port = atoi(val);
        else if (is_config && !strcmp(key, "password"))
            snprintf(cfg_password, sizeof cfg_password, "%s", val);
        else if (is_config && !strcmp(key, "profile"))
            cfg_profile = atoi(val);
        else if (is_config && !strcmp(key, "root"))
            snprintf(cfg_root, sizeof cfg_root, "%s", val);
        else if (is_config && !strcmp(key, "netpool"))
            cfg_netpool = atoi(val);
        else if (is_config && !strcmp(key, "rcvbuf"))
            cfg_rcvbuf = atoi(val);
        else if (is_config && !strcmp(key, "mode"))
            snprintf(cfg_mode, sizeof cfg_mode, "%s", val);
        else if (!strcmp(key, "last_mode"))
            last_mode = atoi(val) ? 1 : 0;
        else if (!strcmp(key, "dest"))
            snprintf(cfg_dest, sizeof cfg_dest, "%s", val);
        else if (!strcmp(key, "ask_dest"))
            cfg_ask_dest = atoi(val);
        else if (!strcmp(key, "sort"))
            cfg_sort = atoi(val);
    }
    fclose(f);
}

static int load_config(void)
{
    char path[300];
    snprintf(path, sizeof path, "%s/config.txt", app_dir);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    fclose(f);
    read_settings("config.txt", 1);
    read_settings("settings.txt", 0);        /* choices made in the app win */
    return 1;
}

static void save_settings(void)
{
    char path[300];
    snprintf(path, sizeof path, "%s/settings.txt", app_dir);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "# written by PSP Downloader\ndest=%s\nask_dest=%d\nsort=%d\nlast_mode=%d\n",
                cfg_dest, cfg_ask_dest, cfg_sort, last_mode);
        fclose(f);
    }
}

/* <root>/PSP/GAME[/<dest>] */
static void game_base(char *out, size_t n, const char *dest)
{
    snprintf(out, n, "%s/PSP/GAME%s%s", cfg_root, dest[0] ? "/" : "", dest);
}

/* ----------------------------------------------------------------- logging */

/*
 * Every event goes to pspdl.log next to the EBOOT (kept below 512 KB, the
 * previous one is pspdl.old.log) and into a ring of recent lines that the
 * app can show and send to the server (POST /psp/log -> psp-client.log).
 */
#define LOG_LINES 300
#define LOG_W 128

static SceUID log_fd = -1;
static char log_ring[LOG_LINES][LOG_W];
static int log_total;            /* lines logged since start */
static int log_sent;             /* lines already sent to the server */
static u64 t_start;

static void lg(const char *fmt, ...)
{
    char line[LOG_W + 1];
    va_list ap;
    int n = snprintf(line, sizeof line - 1, "%8.2f ", (now_us() - t_start) / 1e6);
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - 1 - n, fmt, ap);
    va_end(ap);
    snprintf(log_ring[log_total % LOG_LINES], LOG_W, "%.*s", LOG_W - 1, line);
    log_total++;
    if (log_fd >= 0) {
        n = strlen(line);
        line[n++] = '\n';
        sceIoWrite(log_fd, line, n);
    }
}

static void log_open(void)
{
    char path[300], old[300];
    SceIoStat st;
    Clock t;
    t_start = now_us();
    snprintf(path, sizeof path, "%s/pspdl.log", app_dir);
    snprintf(old, sizeof old, "%s/pspdl.old.log", app_dir);
    if (sceIoGetstat(path, &st) >= 0 && st.st_size > 512 * 1024) {
        sceIoRemove(old);
        if (sceIoRename(path, old) < 0)
            sceIoRename(path, "pspdl.old.log");
    }
    log_fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
    get_clock(&t);
    lg("==== PSP Downloader " VERSION " started %04d-%02d-%02d %02d:%02d:%02d ====",
       t.year, t.month, t.day, t.hour, t.minute, t.second);
}

/* ------------------------------------------------------------ exit callback */

static void usb_shutdown(void);

static int exit_callback(int a, int b, void *c)
{
    lg("exit (HOME)");
    usb_shutdown();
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
    int th = sceKernelCreateThread("update_thread", callback_thread, 0x11, 16 * 1024, 0, 0);  /* lg() needs stack */
    if (th >= 0)
        sceKernelStartThread(th, 0, 0);
}

static void quit(void)
{
    lg("exit");
    usb_shutdown();
    sceKernelExitGame();
}

/* ------------------------------------------------------------------ screen */

/*
 * Drawn with the PSP's graphics chip (GU). Every frame is drawn from scratch
 * by the screens on the layer stack: a full screen (browser, download, ...)
 * at the bottom, pop-ups (menu, message) above it. present() draws all
 * layers into the hidden buffer and shows it at the next vblank.
 *
 * Text and the round shapes come from one 8-bit alpha atlas (font.h, made by
 * tools/make_font.py), drawn through a palette of white with alpha 0..255 so
 * the vertex colour tints it. Game icons are 144x80 RGBA textures.
 */
#define SCR_W 480
#define SCR_H 272
#define BUF_W 512
#define TOP_H 28                 /* title bar */
#define HINT_Y 252               /* button hints bar */

static unsigned int __attribute__((aligned(64))) gu_list[64 * 1024];
static u32 __attribute__((aligned(16))) clut[256];
static float anim_t;             /* seconds since start, for animations */
static int tex_bound;            /* 0 none, 1 atlas sharp, 2 atlas smooth, 3 icon */
static const void *icon_bound;

typedef struct { unsigned short u, v; u32 color; short x, y, z, pad; } TVert;
typedef struct { u32 color; short x, y, z, pad; } CVert;
#define TVERT (GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D)
#define CVERT (GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D)

/* sine of turns (1.0 = full circle), from a table: no libm needed */
static float sin_tab[256];

static void init_sin(void)
{
    double s = 0, c = 1;
    const double ds = 0.024541228522912288, dc = 0.99969881869620425;   /* 2pi/256 */
    for (int i = 0; i < 256; i++) {
        sin_tab[i] = (float)s;
        double ns = s * dc + c * ds;
        c = c * dc - s * ds;
        s = ns;
    }
}

static float tsin(float turns)
{
    float f = turns * 256.0f;
    int i = (int)f;
    if (f < i)
        i--;
    float fr = f - i;
    return sin_tab[i & 255] * (1 - fr) + sin_tab[(i + 1) & 255] * fr;
}

static u32 alpha(u32 color, int a)    /* same colour, alpha scaled by a/255 */
{
    return (color & 0xFFFFFF) | ((u32)(((color >> 24) * a) / 255) << 24);
}

static void no_texture(void)
{
    if (tex_bound) {
        sceGuDisable(GU_TEXTURE_2D);
        tex_bound = 0;
    }
}

static void use_atlas(int smooth)
{
    if (tex_bound == 1 + smooth)
        return;
    sceGuEnable(GU_TEXTURE_2D);
    if (tex_bound != 1 && tex_bound != 2) {
        sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
        sceGuClutLoad(256 / 8, clut);
        sceGuTexMode(GU_PSM_T8, 0, 0, 0);
        sceGuTexImage(0, ATLAS_W, ATLAS_H, ATLAS_W, atlas_a8);
        sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
        sceGuTexFlush();
    }
    sceGuTexFilter(smooth ? GU_LINEAR : GU_NEAREST, smooth ? GU_LINEAR : GU_NEAREST);
    tex_bound = 1 + smooth;
}

static void rect(int x, int y, int w, int h, u32 c)
{
    if (w <= 0 || h <= 0)
        return;
    no_texture();
    CVert *v = sceGuGetMemory(2 * sizeof(CVert));
    v[0] = (CVert){ c, x, y, 0, 0 };
    v[1] = (CVert){ c, x + w, y + h, 0, 0 };
    sceGuDrawArray(GU_SPRITES, CVERT, 2, 0, v);
}

static void gradient(int x, int y, int w, int h, u32 top, u32 bottom)
{
    no_texture();
    CVert *v = sceGuGetMemory(4 * sizeof(CVert));
    v[0] = (CVert){ top, x, y, 0, 0 };
    v[1] = (CVert){ top, x + w, y, 0, 0 };
    v[2] = (CVert){ bottom, x, y + h, 0, 0 };
    v[3] = (CVert){ bottom, x + w, y + h, 0, 0 };
    sceGuDrawArray(GU_TRIANGLE_STRIP, CVERT, 4, 0, v);
}

static void hgradient(int x, int y, int w, int h, u32 left, u32 right)
{
    no_texture();
    CVert *v = sceGuGetMemory(4 * sizeof(CVert));
    v[0] = (CVert){ left, x, y, 0, 0 };
    v[1] = (CVert){ right, x + w, y, 0, 0 };
    v[2] = (CVert){ left, x, y + h, 0, 0 };
    v[3] = (CVert){ right, x + w, y + h, 0, 0 };
    sceGuDrawArray(GU_TRIANGLE_STRIP, CVERT, 4, 0, v);
}

/* A shape from the atlas (circle, button symbols) scaled to size x size. */
static void shape(int id, int x, int y, int size, u32 c)
{
    const ShapeDef *s = &shapes[id];
    use_atlas(1);
    TVert *v = sceGuGetMemory(2 * sizeof(TVert));
    v[0] = (TVert){ s->x, s->y, c, x, y, 0, 0 };
    v[1] = (TVert){ s->x + s->w, s->y + s->h, c, x + size, y + size, 0, 0 };
    sceGuDrawArray(GU_SPRITES, TVERT, 2, 0, v);
}

/* Rounded rectangle: corners are quarters of the atlas circle. */
static void rrect(int x, int y, int w, int h, int r, u32 c)
{
    if (r * 2 > h) r = h / 2;
    if (r * 2 > w) r = w / 2;
    if (r < 2) {
        rect(x, y, w, h, c);
        return;
    }
    rect(x + r, y, w - 2 * r, h, c);
    rect(x, y + r, r, h - 2 * r, c);
    rect(x + w - r, y + r, r, h - 2 * r, c);
    const ShapeDef *s = &shapes[SHAPE_CIRCLE];
    int hw = s->w / 2;
    use_atlas(1);
    TVert *v = sceGuGetMemory(8 * sizeof(TVert));
    for (int i = 0; i < 4; i++) {
        int right = i & 1, low = i >> 1;
        int px = right ? x + w - r : x, py = low ? y + h - r : y;
        int u = s->x + right * hw, vv = s->y + low * hw;
        v[2 * i] = (TVert){ u, vv, c, px, py, 0, 0 };
        v[2 * i + 1] = (TVert){ u + hw, vv + hw, c, px + r, py + r, 0, 0 };
    }
    sceGuDrawArray(GU_SPRITES, TVERT, 8, 0, v);
}

static void clip(int x, int y, int w, int h)
{
    sceGuScissor(x, y, x + w, y + h);
}

static void no_clip(void)
{
    sceGuScissor(0, 0, SCR_W, SCR_H);
}

/* --- text --- */

/* Byte -> glyph index; UTF-8 sequences become one '?' */
static int glyph_index(const unsigned char **p)
{
    unsigned c = *(*p)++;
    if (c >= 0x80) {
        while ((**p & 0xC0) == 0x80)
            (*p)++;
        c = '?';
    }
    if (c < 32 || c > 126)
        c = '?';
    return c - 32;
}

static int text_w(int font, const char *s)
{
    const Glyph *g = fonts[font].g;
    int w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; )
        w += g[glyph_index(&p)].adv;
    return w;
}

/* Draw at most n bytes of s with its top-left at (x, y); returns the end x. */
static int text_n(int font, int x, int y, u32 color, const char *s, int n)
{
    const Glyph *g = fonts[font].g;
    int count = 0;
    for (int i = 0; i < n && s[i]; i++)
        count++;
    if (!count)
        return x;
    use_atlas(0);
    TVert *v = sceGuGetMemory(2 * count * sizeof(TVert)), *o = v;
    const unsigned char *p = (const unsigned char *)s, *end = p + n;
    while (p < end && *p) {
        const Glyph *c = &g[glyph_index(&p)];
        if (c->w) {
            int gx = x + c->ox, gy = y + c->oy;
            *o++ = (TVert){ c->x, c->y, color, gx, gy, 0, 0 };
            *o++ = (TVert){ c->x + c->w, c->y + c->h, color, gx + c->w, gy + c->h, 0, 0 };
        }
        x += c->adv;
    }
    if (o > v)
        sceGuDrawArray(GU_SPRITES, TVERT, o - v, 0, v);
    return x;
}

static int text(int font, int x, int y, u32 color, const char *s)
{
    return text_n(font, x, y, color, s, 1 << 30);
}

static int textf(int font, int x, int y, u32 color, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return text(font, x, y, color, buf);
}

/* Draw s in at most maxw pixels, cut with "..." if it is longer. */
static int text_fit(int font, int x, int y, int maxw, u32 color, const char *s)
{
    if (text_w(font, s) <= maxw)
        return text(font, x, y, color, s);
    const Glyph *g = fonts[font].g;
    int dots = 3 * g['.' - 32].adv, w = 0;
    const unsigned char *p = (const unsigned char *)s, *keep = p;
    while (*p) {
        const unsigned char *q = p;
        int a = g[glyph_index(&q)].adv;
        if (w + a > maxw - dots)
            break;
        w += a;
        p = q;
        keep = p;
    }
    x = text_n(font, x, y, color, s, keep - (const unsigned char *)s);
    return text(font, x, y, color, "...");
}

static void text_right(int font, int right, int y, u32 color, const char *s)
{
    text(font, right - text_w(font, s), y, color, s);
}

static void text_center(int font, int cx, int y, u32 color, const char *s)
{
    text(font, cx - text_w(font, s) / 2, y, color, s);
}

/* Word-wrapped text, at most max_lines; returns the y below it. */
static int text_wrap(int font, int x, int y, int maxw, int max_lines, u32 color, const char *s)
{
    int line_h = fonts[font].line_h - 2;
    for (int line = 0; *s && line < max_lines; line++) {
        if (line == max_lines - 1 || text_w(font, s) <= maxw) {
            text_fit(font, x, y, maxw, color, s);
            return y + line_h;
        }
        /* longest run of words that fits */
        const char *cut = NULL;
        char buf[160];
        for (const char *p = s; *p; p++) {
            if (*p != ' ')
                continue;
            int n = p - s < (int)sizeof buf - 1 ? p - s : (int)sizeof buf - 1;
            memcpy(buf, s, n);
            buf[n] = 0;
            if (text_w(font, buf) > maxw)
                break;
            cut = p;
        }
        if (!cut) {                      /* one long word */
            text_fit(font, x, y, maxw, color, s);
            return y + line_h;
        }
        text_n(font, x, y, color, s, cut - s);
        s = cut + 1;
        y += line_h;
    }
    return y;
}

/* --- colours, 0xAABBGGRR --- */

#define RGBA(r, g, b, a) ((u32)(a) << 24 | (u32)(b) << 16 | (u32)(g) << 8 | (u32)(r))
#define WHITE RGBA(255, 255, 255, 255)
#define TEXT2 RGBA(170, 182, 204, 255)     /* secondary text */
#define DIM RGBA(110, 122, 148, 255)
#define GREEN RGBA(92, 222, 142, 255)
#define YELLOW RGBA(255, 204, 84, 255)
#define RED RGBA(255, 98, 98, 255)
#define CYAN RGBA(96, 206, 255, 255)
#define ACCENT RGBA(64, 132, 255, 255)
#define CARD RGBA(255, 255, 255, 16)
#define CARD_LINE RGBA(255, 255, 255, 28)
#define BTN_CROSS RGBA(132, 172, 255, 255)
#define BTN_CIRCLE RGBA(255, 112, 112, 255)
#define BTN_TRIANGLE RGBA(72, 222, 176, 255)
#define BTN_SQUARE RGBA(242, 144, 222, 255)

/* --- frame --- */

typedef void (*DrawFn)(void *ctx);
#define MAX_LAYERS 8
static struct { DrawFn fn; void *ctx; int opaque; } layers[MAX_LAYERS];
static int layer_count;
static char toast[120];                  /* short message above the hints */
static u32 toast_color;

/* opaque: the layer covers the whole screen, layers below are not drawn */
static void push_layer(DrawFn fn, void *ctx, int opaque)
{
    if (layer_count < MAX_LAYERS) {
        layers[layer_count].fn = fn;
        layers[layer_count].ctx = ctx;
        layers[layer_count].opaque = opaque;
        layer_count++;
    }
}

static void pop_layer(void)
{
    if (layer_count)
        layer_count--;
}

static void set_toast(u32 color, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(toast, sizeof toast, fmt, ap);
    va_end(ap);
    toast_color = color;
}

static void screen_init(void)
{
    init_sin();
    for (int i = 0; i < 256; i++)
        clut[i] = (u32)i << 24 | 0xFFFFFF;
    sceKernelDcacheWritebackAll();       /* atlas and palette: the GPU reads RAM */

    sceGuInit();
    sceGuStart(GU_DIRECT, gu_list);
    sceGuDrawBuffer(GU_PSM_8888, (void *)0, BUF_W);
    sceGuDispBuffer(SCR_W, SCR_H, (void *)(BUF_W * SCR_H * 4), BUF_W);
    sceGuDepthBuffer((void *)(2 * BUF_W * SCR_H * 4), BUF_W);
    sceGuOffset(2048 - SCR_W / 2, 2048 - SCR_H / 2);
    sceGuViewport(2048, 2048, SCR_W, SCR_H);
    sceGuDepthRange(65535, 0);
    sceGuScissor(0, 0, SCR_W, SCR_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_CULL_FACE);
    sceGuShadeModel(GU_SMOOTH);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
}

/* Slow drifting light bands, like the XMB wave. */
static void draw_background(void)
{
    gradient(0, 0, SCR_W, SCR_H, RGBA(10, 16, 34, 255), RGBA(20, 38, 74, 255));
    static const struct { float base, amp, len, speed, thick; u32 color; } band[3] = {
        { 150, 22, 1.3f, 0.030f, 70, RGBA(80, 150, 255, 34) },
        { 170, 30, 0.9f, -0.022f, 50, RGBA(120, 90, 255, 26) },
        { 190, 16, 1.7f, 0.041f, 40, RGBA(80, 220, 255, 22) },
    };
    no_texture();
    for (int b = 0; b < 3; b++) {
        const int n = 40;
        CVert *v = sceGuGetMemory(2 * (n + 1) * sizeof(CVert));
        for (int i = 0; i <= n; i++) {
            float fx = (float)i / n;
            float y = band[b].base + band[b].amp * tsin(fx * band[b].len + anim_t * band[b].speed) +
                      band[b].amp * 0.5f * tsin(fx * 2.3f - anim_t * band[b].speed * 1.7f + b * 0.3f);
            short x = (short)(fx * SCR_W);
            v[2 * i] = (CVert){ band[b].color, x, (short)y, 0, 0 };
            v[2 * i + 1] = (CVert){ band[b].color & 0xFFFFFF, x, (short)(y + band[b].thick), 0, 0 };
        }
        sceGuDrawArray(GU_TRIANGLE_STRIP, CVERT, 2 * (n + 1), 0, v);
        /* thin bright edge along the top of the band */
        CVert *e = sceGuGetMemory(2 * (n + 1) * sizeof(CVert));
        for (int i = 0; i <= n; i++) {
            e[2 * i] = (CVert){ (band[b].color & 0xFFFFFF) | 0x50000000, v[2 * i].x, v[2 * i].y, 0, 0 };
            e[2 * i + 1] = (CVert){ band[b].color & 0xFFFFFF, v[2 * i].x, (short)(v[2 * i].y + 3), 0, 0 };
        }
        sceGuDrawArray(GU_TRIANGLE_STRIP, CVERT, 2 * (n + 1), 0, e);
    }
}

static void draw_toast(void)
{
    if (!toast[0])
        return;
    int w = text_w(FONT_SMALL, toast) + 24;
    if (w > SCR_W - 20)
        w = SCR_W - 20;
    int x = (SCR_W - w) / 2, y = HINT_Y - 26;
    rrect(x, y, w, 22, 11, RGBA(16, 22, 40, 235));
    rrect(x, y, 4, 22, 2, toast_color);
    text_fit(FONT_SMALL, x + 14, y + 3, w - 24, toast_color, toast);
}

static void present(void)
{
    anim_t = (now_us() - t_start) / 1e6f;
    sceGuStart(GU_DIRECT, gu_list);
    tex_bound = -1;
    icon_bound = NULL;
    no_texture();
    no_clip();
    sceGuClearColor(0xFF000000);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    int first = 0;
    for (int i = 0; i < layer_count; i++)
        if (layers[i].opaque)
            first = i;
    draw_background();
    for (int i = first; i < layer_count; i++)
        layers[i].fn(layers[i].ctx);
    no_clip();
    draw_toast();
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuSwapBuffers();
}

/* --- shared widgets --- */

static void human_size(char *out, size_t n, long long bytes)
{
    if (bytes >= 1024LL * 1024 * 1024)
        snprintf(out, n, "%.2f GB", bytes / 1073741824.0);
    else if (bytes >= 1024 * 1024)
        snprintf(out, n, "%.1f MB", bytes / 1048576.0);
    else
        snprintf(out, n, "%lld KB", bytes / 1024);
}

static void card(int x, int y, int w, int h)
{
    rrect(x, y, w, h, 8, CARD);
    rect(x + 8, y, w - 16, 1, CARD_LINE);
}

static void spinner(int cx, int cy, int r, u32 color)
{
    for (int i = 0; i < 8; i++) {
        float a = i / 8.0f;
        int x = cx + (int)(r * tsin(a)), y = cy - (int)(r * tsin(a + 0.25f));
        float k = anim_t * 1.2f - a;
        k -= (int)k;
        if (k < 0)
            k += 1;
        shape(SHAPE_CIRCLE, x - 2, y - 2, 5, alpha(color, 50 + (int)(205 * (1 - k))));
    }
}

/* Progress bar with a moving shine; pct 0..100. */
static void progress_bar(int x, int y, int w, int h, double pct, u32 from, u32 to)
{
    rrect(x, y, w, h, h / 2, RGBA(255, 255, 255, 22));
    int fill = (int)(w * (pct < 0 ? 0 : pct > 100 ? 100 : pct) / 100);
    if (fill < h && pct > 0)
        fill = h;
    if (fill <= 0)
        return;
    rrect(x, y, fill, h, h / 2, to);
    if (fill > 2 * h)
        hgradient(x + h / 2, y, fill - h, h, from, to);
    float k = anim_t * 0.6f;
    k -= (int)k;
    int sx = x + (int)(k * (fill + 60)) - 60;
    clip(x, y, fill, h);
    hgradient(sx, y, 30, h, RGBA(255, 255, 255, 0), RGBA(255, 255, 255, 70));
    hgradient(sx + 30, y, 30, h, RGBA(255, 255, 255, 70), RGBA(255, 255, 255, 0));
    no_clip();
}

/* Wi-Fi, battery and clock, read at most once a second. */
static void draw_status_icons(int right)
{
    static u64 next;
    static int wifi, bat, charging;
    static Clock t;
    if (now_us() >= next) {
        int state = 0;
        next = now_us() + 1000 * 1000;
        if (use_usb)
            wifi = (pdusbState(NULL) & PDUSB_CONFIGURED) != 0;
        else
            wifi = sceNetApctlGetState(&state) == 0 && state == PSP_NET_APCTL_STATE_GOT_IP;
        bat = scePowerGetBatteryLifePercent();
        charging = scePowerIsBatteryCharging() > 0;
        get_clock(&t);
    }
    char clock[16];
    snprintf(clock, sizeof clock, "%02d:%02d", t.hour, t.minute);
    int x = right - text_w(FONT_BOLD, clock);
    text(FONT_BOLD, x, 5, WHITE, clock);

    x -= 34;                                     /* battery */
    u32 bc = bat < 0 ? DIM : bat <= 15 ? RED : bat <= 35 ? YELLOW : WHITE;
    rect(x, 9, 22, 1, bc);
    rect(x, 18, 22, 1, bc);
    rect(x, 9, 1, 10, bc);
    rect(x + 21, 9, 1, 10, bc);
    rect(x + 22, 12, 2, 4, bc);
    if (bat > 0)
        rect(x + 2, 11, (18 * bat + 99) / 100, 6, charging ? GREEN : bc);

    if (use_usb) {                               /* "USB" instead of Wi-Fi bars */
        x -= text_w(FONT_SMALL, "USB") + 10;
        text(FONT_SMALL, x, 7, wifi ? WHITE : RGBA(255, 255, 255, 50), "USB");
        return;
    }
    x -= 24;                                     /* Wi-Fi bars */
    for (int i = 0; i < 3; i++)
        rect(x + i * 5, 17 - 4 * i, 3, 3 + 4 * i, wifi ? WHITE : RGBA(255, 255, 255, 50));
}

static void top_bar(const char *title)
{
    gradient(0, 0, SCR_W, TOP_H, RGBA(6, 10, 22, 235), RGBA(6, 10, 22, 190));
    rect(0, TOP_H, SCR_W, 1, RGBA(255, 255, 255, 30));
    shape(SHAPE_CIRCLE, 9, 7, 14, ACCENT);
    shape(SHAPE_CROSS, 11, 9, 10, WHITE);
    int x = text(FONT_BOLD, 30, 5, WHITE, "PSP Downloader");
    if (title && title[0]) {
        rect(x + 8, 9, 1, 12, RGBA(255, 255, 255, 60));
        text_fit(FONT_BODY, x + 17, 5, 250 - x, TEXT2, title);
    }
    draw_status_icons(SCR_W - 10);
}

/* One button: PS symbols as coloured glyphs, other keys as a small pill. */
static int button_glyph(int x, int cy, const char *key)
{
    int id = -1;
    u32 c = WHITE;
    if (!strcmp(key, "X")) { id = SHAPE_CROSS; c = BTN_CROSS; }
    else if (!strcmp(key, "O")) { id = SHAPE_RING; c = BTN_CIRCLE; }
    else if (!strcmp(key, "[]")) { id = SHAPE_SQUARE; c = BTN_SQUARE; }
    else if (!strcmp(key, "/\\")) { id = SHAPE_TRIANGLE; c = BTN_TRIANGLE; }
    if (id >= 0) {
        shape(SHAPE_CIRCLE, x, cy - 8, 16, RGBA(255, 255, 255, 34));
        shape(id, x + 2, cy - 6, 12, c);
        return 16;
    }
    int w = text_w(FONT_SMALL, key) + 10;
    rrect(x, cy - 7, w, 14, 7, RGBA(255, 255, 255, 40));
    text(FONT_SMALL, x + 5, cy - 7, WHITE, key);
    return w;
}

/* "X:Get|[]:Mark|START:Menu" */
static void hint_bar(const char *spec)
{
    char buf[200];
    gradient(0, HINT_Y, SCR_W, SCR_H - HINT_Y, RGBA(8, 12, 26, 255), RGBA(4, 6, 16, 255));
    rect(0, HINT_Y, SCR_W, 1, RGBA(255, 255, 255, 24));
    snprintf(buf, sizeof buf, "%s", spec);
    int x = 10, cy = HINT_Y + 10;
    for (char *item = strtok(buf, "|"); item; item = strtok(NULL, "|")) {
        char *label = strchr(item + 1, ':');      /* +1: a key can't be empty */
        if (label)
            *label++ = 0;
        x += button_glyph(x, cy, item) + 4;
        if (label)
            x = text(FONT_SMALL, x, cy - 8, TEXT2, label) + 12;
    }
}

/* ------------------------------------------------------------------- input */

#define REPEAT_MASK (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT)
#define REPEAT_DELAY_US 350000
#define REPEAT_RATE_US 55000

static u32 old_buttons;
static u64 next_repeat;

/* Buttons newly pressed since the last call, plus held D-pad repeating. */
static u32 pressed(void)
{
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(&pad, 1);
    u32 now = pad.Buttons, fresh = now & ~old_buttons;
    u64 t = now_us();
    if (fresh & REPEAT_MASK) {
        next_repeat = t + REPEAT_DELAY_US;
    } else if ((now & REPEAT_MASK) && t >= next_repeat) {
        fresh |= now & REPEAT_MASK;
        next_repeat = t + REPEAT_RATE_US;
    }
    old_buttons = now;
    return fresh;
}

static u32 wait_button(u32 mask)
{
    for (;;) {
        present();
        u32 b = pressed() & mask;
        if (b)
            return b;
    }
}

/* Smoothly move *pos toward target (for highlights). */
static void ease(float *pos, float target)
{
    float d = target - *pos;
    *pos = d > -0.5f && d < 0.5f ? target : *pos + d * 0.35f;
}

/* --- message box --- */

typedef struct {
    u32 color;
    const char *title, *l1, *l2, *hint;
    u64 start;
} MsgBox;

static void dim_screen(float since)
{
    int a = (int)(since * 8 * 150);
    rect(0, 0, SCR_W, SCR_H, RGBA(0, 0, 0, a > 150 ? 150 : a));
}

static void draw_message(void *ctx)
{
    MsgBox *m = ctx;
    float since = (now_us() - m->start) / 1e6f;
    dim_screen(since);
    int w = 380, h = 112, x = (SCR_W - w) / 2;
    int y = (SCR_H - h) / 2 - 8 + (since < 0.12f ? (int)((0.12f - since) * 120) : 0);
    rrect(x, y, w, h, 10, RGBA(22, 30, 52, 250));
    rrect(x, y, w, 4, 2, m->color);
    shape(SHAPE_CIRCLE, x + 16, y + 18, 22, alpha(m->color, 60));
    shape(m->color == RED ? SHAPE_CROSS : SHAPE_CIRCLE, x + 21, y + 23, 12, m->color);
    text_fit(FONT_TITLE, x + 48, y + 14, w - 64, WHITE, m->title);
    int ty = y + 50;
    if (m->l1 && m->l1[0])
        ty = text_wrap(FONT_BODY, x + 20, ty, w - 40, 2, m->color == RED ? WHITE : TEXT2, m->l1);
    if (m->l2 && m->l2[0])
        text_wrap(FONT_BODY, x + 20, ty, w - 40, 1, TEXT2, m->l2);
    hint_bar(m->hint);
}

/* Message box over the current screen; returns the button pressed.
 * hint: button hints like "X:OK|O:Back". */
static u32 message(u32 color, const char *title, const char *l1, const char *l2, const char *hint, u32 mask)
{
    MsgBox m = { color, title, l1, l2, hint, now_us() };
    push_layer(draw_message, &m, 0);
    u32 b = wait_button(mask);
    pop_layer();
    return b;
}

static void fatal(const char *msg)
{
    lg("FATAL: %s", msg);
    message(RED, "Error", msg, NULL, "X:Exit", PSP_CTRL_CROSS);
    quit();
}

/* --- pop-up menu --- */

#define MENU_ROWS 7
#define MENU_ROW_H 22

typedef struct {
    const char *title;
    char (*items)[48];
    int n, sel, top;
    float hl;                    /* animated highlight row */
    u64 start;
} MenuBox;

static void draw_menu(void *ctx)
{
    MenuBox *m = ctx;
    float since = (now_us() - m->start) / 1e6f;
    dim_screen(since);
    int rows = m->n < MENU_ROWS ? m->n : MENU_ROWS;
    int w = 320, h = 44 + rows * MENU_ROW_H + 8, x = (SCR_W - w) / 2;
    int y = (HINT_Y + TOP_H - h) / 2 + (since < 0.12f ? (int)((0.12f - since) * 120) : 0);
    rrect(x, y, w, h, 10, RGBA(22, 30, 52, 250));
    rrect(x, y, w, 4, 2, ACCENT);
    text(FONT_TITLE, x + 16, y + 10, WHITE, m->title);
    if (m->n > MENU_ROWS)
        textf(FONT_SMALL, x + w - 60, y + 16, DIM, "%d / %d", m->sel + 1, m->n);
    int ly = y + 44;
    ease(&m->hl, (float)(m->sel - m->top));
    clip(x, ly, w, rows * MENU_ROW_H);
    rrect(x + 8, ly + (int)(m->hl * MENU_ROW_H), w - 16, MENU_ROW_H, 6, alpha(ACCENT, 150));
    for (int i = 0; i < rows; i++) {
        int k = m->top + i;
        text_fit(FONT_BODY, x + 20, ly + i * MENU_ROW_H + 1, w - 40, k == m->sel ? WHITE : TEXT2,
                 m->items[k]);
    }
    no_clip();
    if (m->n > MENU_ROWS) {                       /* scrollbar */
        int th = rows * MENU_ROW_H * MENU_ROWS / m->n;
        rect(x + w - 6, ly + (rows * MENU_ROW_H - th) * m->top / (m->n - MENU_ROWS), 2, th, DIM);
    }
    hint_bar("X:Choose|O:Back");
}

/* Pop-up menu: returns the chosen index, or -1 for O. */
static int menu(const char *title, char items[][48], int n, int sel)
{
    if (sel < 0 || sel >= n)
        sel = 0;
    MenuBox m = { title, items, n, sel, sel >= MENU_ROWS ? sel - MENU_ROWS + 1 : 0, 0, now_us() };
    m.hl = (float)(m.sel - m.top);
    push_layer(draw_menu, &m, 0);
    for (;;) {
        if (m.sel < m.top) m.top = m.sel;
        if (m.sel >= m.top + MENU_ROWS) m.top = m.sel - MENU_ROWS + 1;
        u32 b = wait_button(PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_CROSS | PSP_CTRL_CIRCLE |
                            PSP_CTRL_START);
        if (b & PSP_CTRL_UP) m.sel = (m.sel + n - 1) % n;
        if (b & PSP_CTRL_DOWN) m.sel = (m.sel + 1) % n;
        if (b & (PSP_CTRL_CROSS | PSP_CTRL_CIRCLE | PSP_CTRL_START)) {
            pop_layer();
            return b & PSP_CTRL_CROSS ? m.sel : -1;
        }
    }
}

/* --- status screen (start-up and Wi-Fi) --- */

#define STATUS_LINES 8

static struct {
    const char *title;
    char line[STATUS_LINES][96];
    u32 color[STATUS_LINES];
    int busy;                    /* show the spinner */
} status;

static void draw_status(void *ctx)
{
    top_bar(status.title);
    text_center(FONT_TITLE, SCR_W / 2, 46, WHITE, "PSP Downloader");
    text_center(FONT_SMALL, SCR_W / 2, 72, DIM, use_usb ? "version " VERSION "  -  games from your server through a PC (USB)"
                                                : "version " VERSION "  -  games from your server over Wi-Fi");
    int x = 70, w = SCR_W - 140, y = 96;
    card(x, y, w, 140);
    for (int i = 0; i < STATUS_LINES; i++)
        if (status.line[i][0])
            text_fit(FONT_SMALL, x + 16, y + 8 + i * 16, w - 60, status.color[i], status.line[i]);
    if (status.busy)
        spinner(x + w - 24, y + 22, 9, CYAN);
    hint_bar("HOME:Quit");
}

/* Make the status screen the only screen. */
static void status_begin(const char *title)
{
    memset(&status, 0, sizeof status);
    status.title = title;
    status.busy = 1;
    layer_count = 0;
    push_layer(draw_status, NULL, 1);
}

static void status_line(int i, u32 color, const char *fmt, ...)
{
    va_list ap;
    if (i < 0 || i >= STATUS_LINES)
        return;
    va_start(ap, fmt);
    vsnprintf(status.line[i], sizeof status.line[i], fmt, ap);
    va_end(ap);
    status.color[i] = color;
}

/* ---------------------------------------------------------------- network */

/*
 * Link-order fix for 0x8002013A from sceNetInit.
 *
 * An import table entry says "N functions of library X, stubs start here";
 * the kernel links N consecutive 8-byte stubs. Our LIBS pulled sceNetInet and
 * sceUtility stubs for main.c, then the toolchain's libc glue (linked after
 * LIBS) pulled more of them (socket, recv, ... GetSystemParamInt) from a
 * second pass, placed further away. psp-fixup-imports bumped the counts but
 * the stubs were not contiguous, so the kernel overwrote the neighbouring
 * sceNet/scePower/... stubs with "not linked" when sceNetInet loaded.
 * Referencing every such function here pulls them all in the first pass.
 * Don't use other libc network helpers (inet_ntoa, gethostbyname, ...):
 * they pull more stubs late. "psp-fixup-imports: stubs out of order" in the
 * build output means it happened again.
 * Check a build with: python3 check_imports.py pspdl.prx
 */
void *const pspdl_stub_refs[] __attribute__((used)) = {
    (void *)sceNetInetSocket, (void *)sceNetInetConnect, (void *)sceNetInetSend,
    (void *)sceNetInetRecv, (void *)sceNetInetSetsockopt, (void *)sceNetInetClose,
    (void *)sceNetInetGetErrno, (void *)sceUtilityGetSystemParamInt,
    (void *)pdusbStart, (void *)pdusbStop, (void *)pdusbState, (void *)pdusbRead,
    (void *)pdusbWrite, (void *)kuKernelLoadModule,
};

static struct in_addr server_addr;

static void net_step(int i, const char *what, int ret)
{
    status_line(i, ret < 0 ? RED : DIM, "%s   0x%08X", what, ret);
    lg("%s: 0x%08X", what, ret);
    present();
    if (ret < 0) {
        status.busy = 0;
        fatal("Network start failed - see the red line.");
    }
}

/* 0x80111102: module already loaded, which is fine */
static int load_module(int id)
{
    int r = sceUtilityLoadModule(id);
    return r == (int)0x80111102 ? 0 : r;
}

/* Free/used memory of the network stack's pool: when it runs out, the PSP
 * drops incoming packets (download stalls) and connect() can hang. */
static void log_net_memory(const char *when)
{
    SceNetMallocStat st;
    if (sceNetGetMallocStat(&st) == 0)
        lg("net memory %s: pool %d, max used %d, free %d", when, st.pool, st.maximum, st.free);
}

#ifndef PSP_SYSTEMPARAM_ID_INT_WLAN_POWERSAVE
#define PSP_SYSTEMPARAM_ID_INT_WLAN_POWERSAVE 3
#endif
static int wlan_powersave;    /* "WLAN Power Save" in the PSP settings: slows Wi-Fi a lot */

static void net_init(void)
{
    status_begin("Starting network");
    status_line(0, WHITE, "Starting the network...");
    net_step(1, "LoadModule NET_COMMON", load_module(PSP_MODULE_NET_COMMON));
    net_step(2, "LoadModule NET_INET", load_module(PSP_MODULE_NET_INET));
    /* 512 KB pool: with the sample's 128 KB, incoming Wi-Fi data filled it,
     * packets were dropped (downloads stalled) and the next connect hung */
    if (cfg_netpool < 128)
        cfg_netpool = 128;
    net_step(3, "sceNetInit", sceNetInit(cfg_netpool * 1024, 42, 4 * 1024, 42, 4 * 1024));
    net_step(4, "sceNetInetInit", sceNetInetInit());
    net_step(5, "sceNetApctlInit", sceNetApctlInit(0x8000, 48));
    net_step(6, "sceNetResolverInit", sceNetResolverInit());
    log_net_memory("at start");
    if (sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_WLAN_POWERSAVE, &wlan_powersave) < 0)
        wlan_powersave = 0;
    lg("WLAN power save: %s", wlan_powersave ? "ON (slow)" : "off");
}

static int pick_profile(void)
{
    int ids[10], count = 0, sel = 0;
    char names[10][48];
    for (int i = 1; i <= 10; i++) {
        netData data;
        if (sceUtilityCheckNetParam(i) != 0)
            continue;
        sceUtilityGetNetParam(i, PSP_NETPARAM_NAME, &data);
        ids[count] = i;
        snprintf(names[count], sizeof names[count], "%d. %.40s", i, data.asString);
        count++;
    }
    if (count == 0)
        fatal("No Wi-Fi profiles. Add one in Network Settings.");
    if (cfg_profile > 0)
        return cfg_profile;
    if (count == 1)
        return ids[0];
    status_begin("Wi-Fi");
    for (;;) {
        sel = menu("Choose the Wi-Fi connection", names, count, sel);
        if (sel >= 0)
            return ids[sel];
        sel = 0;
    }
}

static void wifi_connect(void)
{
    int profile = pick_profile();
    status_begin("Wi-Fi");
    if (!sceWlanGetSwitchState())
        status_line(0, YELLOW, "Turn on the Wi-Fi switch on the side of the PSP...");
    while (!sceWlanGetSwitchState()) {
        present();
        sceKernelDelayThread(200 * 1000);
    }

    status_line(0, WHITE, "Connecting with Wi-Fi profile %d...", profile);
    lg("Wi-Fi: connecting with profile %d", profile);
    present();
    int r = sceNetApctlConnect(profile);
    if (r != 0) {
        lg("sceNetApctlConnect: 0x%08X", r);
        fatal("sceNetApctlConnect failed.");
    }

    int last = -1;
    for (int tries = 0; tries < 600; tries++) { /* 30 s */
        int state;
        if (sceNetApctlGetState(&state) != 0)
            break;
        if (state != last) {
            status_line(1, DIM, "state %d of 4", state);
            lg("Wi-Fi state %d", state);
        }
        if (state == PSP_NET_APCTL_STATE_GOT_IP) {
            union SceNetApctlInfo info;
            if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &info) == 0) {
                status_line(1, GREEN, "Connected, PSP IP %s", info.ip);
                lg("Wi-Fi connected, IP %s", info.ip);
            }
            goto resolve;
        }
        if (state == PSP_NET_APCTL_STATE_DISCONNECTED && last > 0)
            { status.busy = 0; fatal("Wi-Fi connection failed. Check the access point."); }
        last = state;
        present();
        sceKernelDelayThread(50 * 1000);
    }
    status.busy = 0;
    fatal("Wi-Fi connection timed out.");

resolve:
    if (inet_aton(cfg_server, &server_addr)) {
        lg("server %s:%d (host header %s)", cfg_server, cfg_port, cfg_host[0] ? cfg_host : cfg_server);
        return;
    }
    status_line(2, WHITE, "Looking up %s...", cfg_server);
    present();
    int rid;
    char rbuf[1024];
    if (sceNetResolverCreate(&rid, rbuf, sizeof rbuf) < 0 ||
        sceNetResolverStartNtoA(rid, cfg_server, &server_addr, 2, 3) < 0)
        fatal("Cannot resolve the server name.");
    sceNetResolverDelete(rid);
    const unsigned char *ip = (const unsigned char *)&server_addr;   /* not inet_ntoa: see stub refs */
    lg("server %s = %d.%d.%d.%d, port %d", cfg_server, ip[0], ip[1], ip[2], ip[3], cfg_port);
}

/* ------------------------------------------------------------- USB tunnel */

/*
 * In USB mode the app has no network of its own. pspdl_usb.prx gives a byte
 * pipe to usbproxy.py on the PC, and on it both sides send frames:
 *
 *   u32 magic 'PSDL' | u8 type | u8 pad | u16 conn | u32 len | len bytes | pad bytes
 *
 * PSP -> PC: HELLO, OPEN "host:port", DATA, CLOSE
 * PC -> PSP: HELLO_ACK, OPEN_OK, OPEN_FAIL "reason", DATA, EOF (server closed)
 *
 * One TCP connection at a time, like the Wi-Fi code; conn numbers each one,
 * so leftovers of an old connection are skipped. pad (0 or 1 byte) keeps a
 * frame from ending exactly on a USB packet boundary: then every frame ends
 * with a short packet and neither side has to send zero-length packets.
 */
#define TUN_MAGIC 0x4C445350u
#define TUN_HDR 12
#define TUN_MAX_PAYLOAD (16 * 1024)
enum {
    T_HELLO = 1, T_OPEN = 2, T_DATA = 3, T_CLOSE = 4,
    T_HELLO_ACK = 0x81, T_OPEN_OK = 0x82, T_OPEN_FAIL = 0x83, T_RDATA = 0x84, T_EOF = 0x85,
};

static int usb_loaded;                        /* pspdl_usb.prx loaded and started */
static int usb_started;                       /* USB on */
static u16 tun_conn, tun_next_conn;           /* open connection, 0 = none */
static int tun_eof;                           /* server closed tun_conn */

static unsigned char tun_rx[16 * 1024];       /* bytes from pdusbRead not used yet */
static int tun_rx_pos, tun_rx_len;
static unsigned char tun_hdr[TUN_HDR];        /* header being collected */
static int tun_hdr_got;
static int tun_type, tun_frame_conn;          /* current frame */
static int tun_left, tun_pad_left;            /* its payload / pad bytes not consumed */
static unsigned char tun_tx[TUN_HDR + TUN_MAX_PAYLOAD + 1];

static u32 get32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static void put32(unsigned char *p, u32 v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

static void tun_reset(void)
{
    tun_rx_pos = tun_rx_len = tun_hdr_got = 0;
    tun_type = tun_frame_conn = tun_left = tun_pad_left = 0;
    tun_conn = 0;
    tun_eof = 0;
}

/* Up to n received bytes: >0 count, 0 nothing within timeout, <0 link down. */
static int tun_take(void *dst, int n, int timeout_us)
{
    if (tun_rx_pos == tun_rx_len) {
        int r = pdusbRead(tun_rx, sizeof tun_rx, timeout_us);
        if (r <= 0)
            return r;
        tun_rx_pos = 0;
        tun_rx_len = r;
    }
    int c = tun_rx_len - tun_rx_pos;
    if (c > n)
        c = n;
    if (dst)
        memcpy(dst, tun_rx + tun_rx_pos, c);
    tun_rx_pos += c;
    return c;
}

/* Skip the rest of the current frame and read the next header.
 * 1 = new frame in tun_type/tun_frame_conn/tun_left, 0 = timeout, <0 = error. */
static int tun_next_frame(int timeout_us)
{
    while (tun_left + tun_pad_left > 0) {
        int want = tun_left > 0 ? tun_left : tun_pad_left;
        int r = tun_take(NULL, want, timeout_us);
        if (r <= 0)
            return r;
        if (tun_left > 0)
            tun_left -= r;
        else
            tun_pad_left -= r;
    }
    while (tun_hdr_got < TUN_HDR) {
        int r = tun_take(tun_hdr + tun_hdr_got, TUN_HDR - tun_hdr_got, timeout_us);
        if (r <= 0)
            return r;
        tun_hdr_got += r;
    }
    tun_hdr_got = 0;
    if (get32(tun_hdr) != TUN_MAGIC) {
        lg("USB: bad frame magic %08X, resetting", get32(tun_hdr));
        tun_reset();
        return -2;
    }
    tun_type = tun_hdr[4];
    tun_pad_left = tun_hdr[5];
    tun_frame_conn = tun_hdr[6] | tun_hdr[7] << 8;
    tun_left = (int)get32(tun_hdr + 8);
    return 1;
}

/* Read up to n payload bytes of the current frame. */
static int tun_payload(void *dst, int n, int timeout_us)
{
    if (n > tun_left)
        n = tun_left;
    if (n <= 0)
        return 0;
    int r = tun_take(dst, n, timeout_us);
    if (r > 0)
        tun_left -= r;
    return r;
}

static int tun_send(int type, int conn, const void *data, int len)
{
    do {
        int n = len > TUN_MAX_PAYLOAD ? TUN_MAX_PAYLOAD : len;
        int pad = (TUN_HDR + n) % 64 == 0;    /* 64 | 512: full and high speed packets */
        put32(tun_tx, TUN_MAGIC);
        tun_tx[4] = type;
        tun_tx[5] = pad;
        tun_tx[6] = conn;
        tun_tx[7] = conn >> 8;
        put32(tun_tx + 8, n);
        if (n)
            memcpy(tun_tx + TUN_HDR, data, n);
        tun_tx[TUN_HDR + n] = 0;
        int r = pdusbWrite(tun_tx, TUN_HDR + n + pad);
        if (r < 0) {
            lg("USB: send failed (%d)", r);
            return -1;
        }
        data = (const char *)data + n;
        len -= n;
    } while (len > 0);
    return 0;
}

/* Ask usbproxy to connect to the server; 0 = connected. */
static int usb_connect(void)
{
    char target[160];
    if (++tun_next_conn == 0)
        tun_next_conn = 1;
    tun_conn = tun_next_conn;
    tun_eof = 0;
    int n = snprintf(target, sizeof target, "%s:%d", cfg_server, cfg_port);
    if (tun_send(T_OPEN, tun_conn, target, n) < 0) {
        tun_conn = 0;
        return -1;
    }
    u64 start = now_us();
    while (now_us() - start < STALL_US) {
        int r = tun_next_frame(1000 * 1000);
        if (r < 0)
            break;
        if (r == 0 || tun_frame_conn != tun_conn)
            continue;                         /* leftovers of an older connection */
        if (tun_type == T_OPEN_OK)
            return 0;
        if (tun_type == T_OPEN_FAIL) {
            char why[120];
            int got = tun_payload(why, sizeof why - 1, 1000 * 1000);
            why[got > 0 ? got : 0] = 0;
            lg("USB: PC could not connect to %s: %s", target, why);
            tun_conn = 0;
            return -1;
        }
    }
    lg("USB: no answer to OPEN %s", target);
    tun_conn = 0;
    return -1;
}

/* Like recv with a 1 s timeout: >0 bytes, 0 server closed, <0 nothing yet. */
static int usb_recv(void *dst, int n)
{
    for (;;) {
        if (tun_eof)
            return 0;
        if (tun_type == T_RDATA && tun_frame_conn == tun_conn && tun_left > 0)
        {
            int r = tun_payload(dst, n, 1000 * 1000);
            return r > 0 ? r : -1;
        }
        int r = tun_next_frame(1000 * 1000);
        if (r <= 0)
            return -1;
        if (tun_frame_conn != tun_conn)
            continue;
        if (tun_type == T_EOF) {
            tun_eof = 1;
            return 0;
        }
    }
}

static void usb_close(void)
{
    if (tun_conn)
        tun_send(T_CLOSE, tun_conn, NULL, 0);
    tun_conn = 0;
}

static void usb_shutdown(void)
{
    if (usb_started) {
        usb_close();
        pdusbStop();
        usb_started = 0;
    }
}

/* Load pspdl_usb.prx (next to the EBOOT) and turn USB on. 0 = OK. */
static int usb_start(void)
{
    char path[300];
    int r, status;
    SceUID mod;
    snprintf(path, sizeof path, "%s/pspdl_usb.prx", app_dir);
    if (usb_loaded)
        goto start_usb;
    mod = sceKernelLoadModule(path, 0, NULL);
    if (mod < 0) {                            /* user apps may not load kernel modules: */
        lg("sceKernelLoadModule %s: 0x%08X, trying kubridge", path, mod);
        mod = kuKernelLoadModule(path, 0, NULL);   /* the CFW's kubridge can */
    }
    if (mod < 0) {
        lg("load %s: 0x%08X", path, mod);
        return mod;
    }
    r = sceKernelStartModule(mod, 0, NULL, &status, NULL);
    if (r < 0) {
        lg("start pspdl_usb.prx: 0x%08X", r);
        return r;
    }
    usb_loaded = 1;
start_usb:
    r = pdusbStart();
    lg("pdusbStart: 0x%08X", r);
    if (r < 0)
        return r;
    usb_started = 1;
    tun_reset();
    return 0;
}

/* Wait for the cable and usbproxy on the PC. 1 = ready, 0 = user pressed O. */
static int usb_wait_for_pc(void)
{
    status_begin("USB");
    status_line(0, WHITE, "Connect the PSP to a PC with a USB cable");
    status_line(1, WHITE, "and start usbproxy on the PC:  python usbproxy.py");
    status_line(3, DIM, "O: back to the connection choice");
    int last_state = -1;
    u64 next_hello = 0;
    for (;;) {
        int gen = 0, st = pdusbState(&gen);
        if (st != last_state) {
            status_line(5, st & PDUSB_CONFIGURED ? GREEN : st & PDUSB_CABLE ? YELLOW : DIM, "%s",
                        st & PDUSB_CONFIGURED ? "PC found, waiting for usbproxy..." :
                        st & PDUSB_CABLE ? "Cable connected, waiting for the PC..." :
                        "No USB cable connected");
            lg("USB state 0x%x", st);
            last_state = st;
        }
        present();
        if (pressed() & PSP_CTRL_CIRCLE)
            return 0;
        if (!(st & PDUSB_CONFIGURED) || now_us() < next_hello) {
            sceKernelDelayThread(50 * 1000);
            continue;
        }
        /* say hello; usbproxy answers with its version */
        next_hello = now_us() + 1000 * 1000;
        tun_reset();
        if (tun_send(T_HELLO, 0, "PSPDL " VERSION, strlen("PSPDL " VERSION)) < 0)
            continue;                          /* PC not reading yet: usbproxy not running */
        u64 start = now_us();
        while (now_us() - start < 1000 * 1000) {
            int r = tun_next_frame(200 * 1000);
            if (r < 0)
                break;
            if (r > 0 && tun_type == T_HELLO_ACK) {
                char who[64];
                int got = tun_payload(who, sizeof who - 1, 200 * 1000);
                who[got > 0 ? got : 0] = 0;
                lg("USB: connected to %s", who);
                status_line(5, GREEN, "Connected to %s", who);
                status_line(6, DIM, "server %s:%d (through the PC)", cfg_server, cfg_port);
                present();
                return 1;
            }
        }
    }
}

/* --------------------------------------------------- Wi-Fi or USB choice */

/* Pick Wi-Fi or USB (config.txt mode=, else ask) and get online. */
static void go_online(void)
{
    for (;;) {
        int mode;
        if (!strcmp(cfg_mode, "wifi"))
            mode = 0;
        else if (!strcmp(cfg_mode, "usb"))
            mode = 1;
        else {
            char items[2][48];
            snprintf(items[0], sizeof items[0], "Wi-Fi  (the PSP's own connection)");
            snprintf(items[1], sizeof items[1], "USB cable  (internet through a PC)");
            status_begin("Connection");
            status_line(0, WHITE, "How should the PSP download games?");
            status.busy = 0;
            mode = menu("Connect through", items, 2, last_mode);
            if (mode < 0)
                continue;
            if (mode != last_mode) {
                last_mode = mode;
                save_settings();
            }
        }
        lg("mode: %s", mode ? "USB" : "Wi-Fi");
        if (mode == 0) {
            use_usb = 0;
            net_init();
            wifi_connect();
            return;
        }
        use_usb = 1;
        if (!usb_started) {
            status_begin("USB");
            status_line(0, WHITE, "Starting USB...");
            present();
            int r = usb_start();
            if (r < 0) {
                char why[64];
                snprintf(why, sizeof why, "Error 0x%08X. Is pspdl_usb.prx next to EBOOT.PBP?", r);
                status.busy = 0;
                message(RED, "USB could not start", why, NULL, "X:OK", PSP_CTRL_CROSS);
                use_usb = 0;
                if (strcmp(cfg_mode, "usb"))
                    continue;
                fatal("USB could not start.");
            }
        }
        if (usb_wait_for_pc())
            return;
        usb_shutdown();
        use_usb = 0;
        if (!strcmp(cfg_mode, "usb"))
            quit();
    }
}

/* ------------------------------------------------------------------- http */

/*
 * Raw sceNetInet sockets with a 1 s receive timeout: a stalled connection
 * never blocks the app, so the screen keeps updating, O still cancels, and a
 * download that gets no data for STALL_US reconnects and resumes.
 */
typedef struct {
    int fd;
    char buf[4096];
    int pos, len;          /* body bytes already read together with headers */
    int status;
    long long length;      /* Content-Length, -1 if missing */
    int err;               /* errno of the last failed recv */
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

static void set_timeouts(int fd)
{
    /* the PSP takes microseconds as a u32; fall back to a struct timeval */
    u32 us = 1000 * 1000;
    struct timeval tv = { 1, 0 };
    if (sceNetInetSetsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &us, sizeof us) < 0 &&
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) < 0)
        lg("SO_RCVTIMEO not accepted, errno %d", sceNetInetGetErrno());
    if (sceNetInetSetsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &us, sizeof us) < 0)
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

/* Socket or USB tunnel, depending on the mode. */
static int net_send(Http *h, const char *data, int len)
{
    if (use_usb)
        return tun_send(T_DATA, tun_conn, data, len) < 0 ? -1 : len;
    return sceNetInetSend(h->fd, data, len, 0);
}

static int net_recv(Http *h, void *dst, int n)
{
    if (use_usb) {
        int r = usb_recv(dst, n);
        if (r < 0)
            h->err = 11;                     /* EAGAIN: like a socket timeout */
        return r;
    }
    int r = sceNetInetRecv(h->fd, dst, n, 0);
    if (r < 0)
        h->err = sceNetInetGetErrno();
    return r;
}

static void http_close(Http *h)
{
    if (h->fd >= 0) {
        if (use_usb)
            usb_close();
        else
            sceNetInetClose(h->fd);
    }
    h->fd = -1;
}

/* Read the response headers of an open request. Returns 0 on success and
 * closes the connection on failure. */
static int http_headers(Http *h)
{
    char *end = NULL;
    u64 start = now_us();
    while (!end) {
        if (h->len >= (int)sizeof h->buf - 1) {
            lg("response headers too long");
            goto fail;
        }
        int r = net_recv(h, h->buf + h->len, sizeof h->buf - 1 - h->len);
        if (r == 0) {
            lg("closed before headers (%d bytes)", h->len);
            goto fail;
        }
        if (r < 0) {                    /* timeout tick (or error) */
            if (now_us() - start > STALL_US) {
                lg("no response headers in %d s, errno %d", STALL_US / 1000000, h->err);
                goto fail;
            }
            sceKernelDelayThread(20 * 1000);
            continue;
        }
        h->len += r;
        h->buf[h->len] = 0;
        end = strstr(h->buf, "\r\n\r\n");
    }
    *end = 0;
    if (sscanf(h->buf, "HTTP/%*s %d", &h->status) != 1) {
        lg("bad status line");
        goto fail;
    }
    for (char *line = strstr(h->buf, "\r\n"); line; line = strstr(line + 2, "\r\n")) {
        if (!strncasecmp(line + 2, "Content-Length:", 15))
            h->length = atoll(line + 17);
    }
    h->pos = end + 4 - h->buf;
    return 0;
fail:
    http_close(h);
    return -1;
}

/*
 * Send a request and read the response headers. from/to: byte range (to < 0
 * = to the end, from <= 0 and to < 0 = no Range header). Returns 0 on success.
 *
 * body == NULL with body_len > 0 sends only the request head, with that
 * Content-Length: the caller then pushes the body itself with net_send() and
 * reads the answer with http_headers(). That is how a UMD dump goes straight
 * from the drive into the socket, without holding a whole piece in memory.
 */
static int http_open(Http *h, const char *method, const char *path, long long from, long long to,
                     const char *body, int body_len)
{
    char req[1400], auth[340] = "", userpass[140], enc[300], range[80] = "", clen[48] = "";
    memset(h, 0, sizeof *h);
    h->length = -1;
    u64 t0 = now_us();

    if (use_usb) {
        if (usb_connect() < 0) {
            lg("%s %s: USB connect failed after %d ms", method, path, (int)((now_us() - t0) / 1000));
            return -1;
        }
        h->fd = 0;                           /* "open" for http_close */
        goto connected;
    }
    h->fd = sceNetInetSocket(AF_INET, SOCK_STREAM, 0);
    if (h->fd < 0) {
        lg("%s %s: socket failed, errno %d", method, path, sceNetInetGetErrno());
        return -1;
    }
    set_timeouts(h->fd);
    if (cfg_rcvbuf > 0) {    /* bigger = faster, but it comes out of the netpool */
        int rcvbuf = cfg_rcvbuf * 1024;
        if (sceNetInetSetsockopt(h->fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf) < 0)
            lg("SO_RCVBUF %d KB not accepted, errno %d", cfg_rcvbuf, sceNetInetGetErrno());
    }

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(cfg_port);
    sa.sin_addr = server_addr;
    if (sceNetInetConnect(h->fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        lg("%s %s: connect failed after %d ms, errno %d", method, path,
           (int)((now_us() - t0) / 1000), sceNetInetGetErrno());
        goto fail;
    }

connected:
    if (cfg_password[0]) {
        snprintf(userpass, sizeof userpass, "psp:%s", cfg_password);
        base64(userpass, enc);
        snprintf(auth, sizeof auth, "Authorization: Basic %s\r\n", enc);
    }
    if (to >= 0)
        snprintf(range, sizeof range, "Range: bytes=%lld-%lld\r\n", from, to);
    else if (from > 0)
        snprintf(range, sizeof range, "Range: bytes=%lld-\r\n", from);
    if (body || body_len > 0)
        snprintf(clen, sizeof clen, "Content-Length: %d\r\n", body_len);
    int n = snprintf(req, sizeof req,
                     "%s %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: PSPDownloader/" VERSION "\r\n"
                     "Connection: close\r\n%s%s%s\r\n",
                     method, path, cfg_host[0] ? cfg_host : cfg_server, auth, range, clen);
    if (n >= (int)sizeof req)
        goto fail;
    for (int pass = 0; pass < 2; pass++) {
        const char *data = pass ? body : req;
        int len = pass ? body_len : n;
        for (int sent = 0; data && sent < len; ) {
            int r = net_send(h, data + sent, len - sent);
            if (r <= 0) {
                lg("%s %s: send failed, errno %d", method, path, use_usb ? 0 : sceNetInetGetErrno());
                goto fail;
            }
            sent += r;
        }
    }

    if (!body && body_len > 0)
        return 0;                       /* the caller sends the body and reads the answer */
    if (http_headers(h) < 0) {
        lg("%s %s: no usable answer", method, path);
        return -1;                      /* http_headers closed the connection */
    }
    return 0;
fail:
    http_close(h);
    return -1;
}

/* >0 bytes read, 0 end of stream, <0 nothing this time (timeout or error) */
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
    return net_recv(h, dst, n);
}

/* GET/POST returning a small text body in a malloc'd, 0-terminated buffer. */
static char *http_text(const char *method, const char *path, const char *body, int body_len, int *status)
{
    Http h;
    *status = 0;
    if (http_open(&h, method, path, 0, -1, body, body_len) < 0)
        return NULL;
    *status = h.status;
    char *out = malloc(LIST_MAX + 1);
    int len = 0;
    u64 last = now_us();
    while (out && len < LIST_MAX) {
        if (h.length >= 0 && len >= h.length)
            break;
        int r = http_read(&h, out + len, LIST_MAX - len);
        if (r == 0)
            break;
        if (r < 0) {
            if (now_us() - last > STALL_US) {
                lg("%s %s: body stalled at %d bytes, errno %d", method, path, len, h.err);
                break;
            }
            sceKernelDelayThread(20 * 1000);
            continue;
        }
        len += r;
        last = now_us();
    }
    http_close(&h);
    if (out)
        out[len] = 0;
    if (h.status != 200)
        lg("%s %s -> HTTP %d", method, path, h.status);
    return out;
}

/* Send the log lines the server has not seen yet. Returns the HTTP status. */
static int send_log(void)
{
    int first = log_sent > log_total - LOG_LINES ? log_sent : log_total - LOG_LINES;
    int last = log_total, status = 0, len = 0;
    if (first < 0)
        first = 0;
    if (first >= last)
        return 200;
    char *body = malloc((last - first) * (LOG_W + 1) + 1);
    if (!body)
        return 0;
    for (int i = first; i < last; i++)
        len += sprintf(body + len, "%s\n", log_ring[i % LOG_LINES]);
    char *reply = http_text("POST", "/psp/log", body, len, &status);
    free(reply);
    free(body);
    if (status == 200)
        log_sent = last;
    else
        lg("sending the log failed (HTTP %d)", status);
    return status;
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
    char tmp[720];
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
    char *folder;
    long long size;
    signed char installed;        /* -1 = not checked yet; checked when needed */
    char marked;
} Game;

enum { TAB_ALL, TAB_MISSING, TAB_INSTALLED };

static Game *games;
static int game_count, game_cap;  /* loaded so far */
static int game_total;            /* on the server */
static int load_failed;           /* stop background loading after an error */
static int *view;                 /* indices of the games shown (tab + search + sort) */
static int view_count;
static int tab = TAB_ALL;
static char query[32];            /* search text, "" = show all */
static long long free_bytes = -1; /* cached: reading it from the stick is slow */

/* Folders in PSP/GAME without an EBOOT.PBP: categories like PSP_GAMES. */
#define MAX_CATS 64
static char cats[MAX_CATS][64];
static int cat_count;

/* Sorted names of every game folder on the stick (PSP/GAME and categories):
 * "installed?" is a binary search instead of one stat per game and folder. */
static char **inst;
static int inst_count, inst_cap;

static int cmp_name(const void *a, const void *b)
{
    return strcasecmp(*(char *const *)a, *(char *const *)b);
}

static void add_installed(const char *name)
{
    if (inst_count == inst_cap) {
        int cap = inst_cap ? inst_cap * 2 : 128;
        char **n = realloc(inst, cap * sizeof *n);
        if (!n)
            return;
        inst = n;
        inst_cap = cap;
    }
    if ((inst[inst_count] = strdup(name)))
        inst_count++;
}

/* List one folder; in PSP/GAME itself (top) also find the category folders. */
static void scan_dir(const char *dest, int top)
{
    char base[300], p[600];
    SceIoDirent ent;
    game_base(base, sizeof base, dest);
    SceUID d = sceIoDopen(base);
    if (d < 0)
        return;
    memset(&ent, 0, sizeof ent);
    while (sceIoDread(d, &ent) > 0) {
        if (FIO_S_ISDIR(ent.d_stat.st_mode) && ent.d_name[0] != '.') {
            int is_cat = 0;
            if (top) {
                snprintf(p, sizeof p, "%s/%s/EBOOT.PBP", base, ent.d_name);
                is_cat = file_size(p) < 0;
            }
            if (!is_cat)
                add_installed(ent.d_name);
            else if (cat_count < MAX_CATS && strlen(ent.d_name) < sizeof cats[0])
                snprintf(cats[cat_count++], sizeof cats[0], "%s", ent.d_name);
        }
        memset(&ent, 0, sizeof ent);
    }
    sceIoDclose(d);
}

/* Read what is on the stick: category folders and installed game folders. */
static void scan_stick(void)
{
    for (int i = 0; i < inst_count; i++)
        free(inst[i]);
    inst_count = 0;
    cat_count = 0;
    scan_dir("", 1);
    for (int i = 0; i < cat_count; i++)
        scan_dir(cats[i], 0);
    qsort(inst, inst_count, sizeof *inst, cmp_name);
    for (int i = 0; i < game_count; i++)
        games[i].installed = -1;
    lg("stick: %d game folders, %d category folders", inst_count, cat_count);
}

static void split_name(const char *folder, char *name, int name_n, char *id);
static void icons_clear(void);

/*
 * Folder name on the PSP: the game ID alone (ULUS12345). Long names with
 * spaces and symbols show up as "Corrupted Data" in the XMB. Without an ID
 * the server name is used, cut to 32 safe characters.
 */
static void local_name(const char *folder, char *out, size_t n)
{
    char name[64], id[16];
    split_name(folder, name, sizeof name, id);
    if (id[0]) {
        for (int i = 0; id[i]; i++)
            id[i] = toupper((unsigned char)id[i]);
        snprintf(out, n, "%s", id);
        return;
    }
    size_t o = 0;
    for (const char *p = folder; *p && o + 1 < n && o < 32; p++)
        out[o++] = isalnum((unsigned char)*p) || *p == '-' ? *p : '_';
    out[o] = 0;
    if (!o)
        snprintf(out, n, "GAME");
}

static int on_stick(const char *name)
{
    return inst_count && bsearch(&name, inst, inst_count, sizeof *inst, cmp_name) != NULL;
}

/* Installed = a folder named like the game ID, or like the full server name
 * (downloads of older versions). */
static int is_installed(Game *g)
{
    if (g->installed < 0) {
        char local[64];
        local_name(g->folder, local, sizeof local);
        g->installed = on_stick(local) || on_stick(g->folder);
    }
    return g->installed;
}

/* "Name_ULUS12345" -> name "Name", id "ULUS12345" (id "" if there is none) */
static void split_name(const char *folder, char *name, int name_n, char *id)
{
    const char *us = strrchr(folder, '_');
    id[0] = 0;
    if (us && strlen(us + 1) == 9) {
        const char *s = us + 1;
        int ok = 1;
        for (int i = 0; i < 9; i++)
            ok &= i < 4 ? isalpha((unsigned char)s[i]) != 0 : isdigit((unsigned char)s[i]) != 0;
        if (ok) {
            strcpy(id, s);
            snprintf(name, name_n, "%.*s", (int)(us - folder), folder);
            for (char *c = name; *c; c++)
                if (*c == '_')
                    *c = ' ';
            return;
        }
    }
    snprintf(name, name_n, "%s", folder);
}

static const char *region(const char *id)
{
    if (!id[0])
        return "";
    switch (toupper((unsigned char)id[2])) {
    case 'U': return "USA";
    case 'E': return "Europe";
    case 'J': return "Japan";
    case 'A': return "Asia";
    case 'K': return "Korea";
    case 'H': return "Hong Kong";
    default: return "";
    }
}

static int contains_nocase(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == n)
            return 1;
    }
    return n == 0;
}

static int cmp_size(const void *a, const void *b)
{
    long long x = games[*(const int *)a].size, y = games[*(const int *)b].size;
    return x < y ? 1 : x > y ? -1 : *(const int *)a - *(const int *)b;
}

static void build_view(void)
{
    view_count = 0;
    for (int i = 0; i < game_count && view; i++) {
        Game *g = &games[i];
        if (!contains_nocase(g->folder, query))
            continue;
        if ((tab == TAB_MISSING && is_installed(g)) || (tab == TAB_INSTALLED && !is_installed(g)))
            continue;
        view[view_count++] = i;
    }
    if (cfg_sort == 1)
        qsort(view, view_count, sizeof *view, cmp_size);
}

static void show_http_error(int status)
{
    char msg[200];
    if (status == 0)
        snprintf(msg, sizeof msg, "Cannot reach %s:%d.", cfg_server, cfg_port);
    else if (status == 401)
        snprintf(msg, sizeof msg, "Wrong password in config.txt (HTTP 401).");
    else if (status >= 300 && status < 400)
        snprintf(msg, sizeof msg, "HTTP %d: redirected to HTTPS (Caddyfile).", status);
    else
        snprintf(msg, sizeof msg, "Server answered HTTP %d.", status);
    set_toast(RED, "%s", msg);
}

/* Fetch the next PAGE games. A server without paging sends the whole list. */
static int load_page(int refresh)
{
    char path[96];
    int status, before = game_count, has_total = 0;
    snprintf(path, sizeof path, "/psp/games?start=%d&count=%d%s", game_count, PAGE,
             refresh ? "&refresh=1" : "");
    u64 t0 = now_us();
    char *text = http_text("GET", path, NULL, 0, &status);
    if (!text || status != 200) {
        show_http_error(text ? status : 0);
        free(text);
        load_failed = 1;
        return -1;
    }
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char *tab_ch = strchr(line, '\t');
        if (!tab_ch)
            continue;
        *tab_ch = 0;
        if (!strcmp(line, "#total")) {
            game_total = atoi(tab_ch + 1);
            has_total = 1;
            continue;
        }
        if (game_count == game_cap) {
            int cap = game_cap ? game_cap * 2 : 256;
            Game *g = realloc(games, cap * sizeof *g);
            if (g)
                games = g;
            int *v = realloc(view, cap * sizeof *v);
            if (v)
                view = v;
            if (!g || !v)
                break;
            game_cap = cap;
        }
        Game *g = &games[game_count];
        if (!(g->folder = strdup(line)))
            break;
        g->size = atoll(tab_ch + 1);
        g->installed = -1;
        g->marked = 0;
        game_count++;
    }
    free(text);
    if (!has_total || game_count == before)  /* old server, or nothing more */
        game_total = game_count;
    lg("list: %d..%d of %d in %d ms", before, game_count, game_total, (int)((now_us() - t0) / 1000));
    build_view();
    return 0;
}

/* Start over: forget the list, read the stick, fetch the first page. */
static int load_games(int refresh)
{
    for (int i = 0; i < game_count; i++)
        free(games[i].folder);
    game_count = game_total = view_count = 0;
    load_failed = 0;
    icons_clear();
    set_toast(CYAN, "Loading the game list from %s...", cfg_server);
    present();
    scan_stick();
    free_bytes = free_space();
    if (load_page(refresh) < 0)
        return -1;
    toast[0] = 0;
    return 0;
}

/* Fetch every remaining page (search and tabs need the whole list). */
static void load_all(void)
{
    while (game_count < game_total && !load_failed) {
        set_toast(CYAN, "Loading the game list... %d of %d", game_count, game_total);
        present();
        load_page(0);
    }
    if (!load_failed)
        toast[0] = 0;
}

/* ------------------------------------------------------------------ icons */

/*
 * ICON0 of the selected game, fetched while the list is idle from
 * /psp/icon/<folder> (144x80 RGBA made by the server) and kept in a small
 * cache. A 404 means the game has no icon; any other error turns icons off
 * for a while so a slow or old server doesn't slow the list down.
 */
#define ICON_W 144
#define ICON_H 80
#define ICON_BYTES (ICON_W * ICON_H * 4)
#define ICON_SLOTS 24

typedef struct {
    const char *key;             /* Game.folder pointer */
    int have;                    /* 1 = pix holds the icon, 0 = the game has none */
    u32 *pix;
    u32 used;
} Icon;

static Icon icons[ICON_SLOTS];
static u32 icon_clock;
static u64 icons_off_until;      /* after errors */
static int icons_disabled;       /* server without /psp/icon */

static Icon *icon_find(const char *key)
{
    for (int i = 0; i < ICON_SLOTS; i++)
        if (icons[i].key == key) {
            icons[i].used = ++icon_clock;
            return &icons[i];
        }
    return NULL;
}

static void icons_clear(void)
{
    for (int i = 0; i < ICON_SLOTS; i++)
        icons[i].key = NULL;
}

/* Fetch an icon (url_prefix + key) unless it is cached. Blocks for one small request. */
static Icon *icon_fetch_url(const char *folder, const char *url_prefix)
{
    Icon *ic = icon_find(folder);
    if (ic || icons_disabled || now_us() < icons_off_until)
        return ic;
    Icon *slot = &icons[0];
    for (int i = 0; i < ICON_SLOTS; i++) {
        if (!icons[i].key) { slot = &icons[i]; break; }
        if (icons[i].used < slot->used) slot = &icons[i];
    }
    if (!slot->pix && !(slot->pix = memalign(16, ICON_BYTES)))
        return NULL;
    slot->key = NULL;

    char enc[600], path[640];
    Http h;
    url_encode(folder, enc, sizeof enc);
    snprintf(path, sizeof path, "%s%s", url_prefix, enc);
    if (http_open(&h, "GET", path, 0, -1, NULL, 0) < 0) {
        icons_off_until = now_us() + 15 * 1000 * 1000;
        return NULL;
    }
    int got = 0;
    if (h.status == 200) {
        u64 last = now_us();
        while (got < ICON_BYTES) {
            int r = http_read(&h, (char *)slot->pix + got, ICON_BYTES - got);
            if (r == 0)
                break;
            if (r < 0) {
                if (now_us() - last > 3 * 1000 * 1000)
                    break;
                continue;
            }
            got += r;
            last = now_us();
        }
    }
    http_close(&h);
    if (h.status == 200 && got == ICON_BYTES) {
        sceKernelDcacheWritebackRange(slot->pix, ICON_BYTES);
        slot->have = 1;
    } else if (h.status == 404) {
        slot->have = 0;
    } else {
        if (h.status != 200) {
            icons_disabled = 1;
            lg("icons: HTTP %d, icons off (update webserver.py?)", h.status);
        } else {
            icons_off_until = now_us() + 15 * 1000 * 1000;
            lg("icons: %s: got %d of %d bytes", folder, got, ICON_BYTES);
        }
        return NULL;
    }
    slot->key = folder;
    slot->used = ++icon_clock;
    return slot;
}

static Icon *icon_fetch(const char *folder)
{
    return icon_fetch_url(folder, "/psp/icon/");
}

static void draw_icon(Icon *ic, const char *name, int x, int y)
{
    rrect(x - 2, y - 2, ICON_W + 4, ICON_H + 4, 5, RGBA(0, 0, 0, 90));
    if (ic && ic->have) {
        sceGuEnable(GU_TEXTURE_2D);
        if (tex_bound != 3 || icon_bound != ic->pix) {
            sceGuTexMode(GU_PSM_8888, 0, 0, 0);
            sceGuTexImage(0, 256, 128, ICON_W, ic->pix);
            sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
            sceGuTexFilter(GU_NEAREST, GU_NEAREST);
            sceGuTexFlush();
            tex_bound = 3;
            icon_bound = ic->pix;
        }
        TVert *v = sceGuGetMemory(2 * sizeof(TVert));
        v[0] = (TVert){ 0, 0, WHITE, x, y, 0, 0 };
        v[1] = (TVert){ ICON_W, ICON_H, WHITE, x + ICON_W, y + ICON_H, 0, 0 };
        sceGuDrawArray(GU_SPRITES, TVERT, 2, 0, v);
        return;
    }
    /* no icon (yet): a tile with the first letters of the name */
    gradient(x, y, ICON_W, ICON_H, RGBA(52, 84, 160, 255), RGBA(24, 36, 80, 255));
    char initials[4] = "";
    int n = 0;
    for (const char *p = name; *p && n < 2; p++)
        if (isalnum((unsigned char)*p) && (p == name || p[-1] == ' '))
            initials[n++] = toupper((unsigned char)*p);
    initials[n] = 0;
    text_center(FONT_TITLE, x + ICON_W / 2, y + ICON_H / 2 - 14, alpha(WHITE, 200), initials);
    if (!ic && !icons_disabled)
        spinner(x + ICON_W - 12, y + 12, 5, alpha(WHITE, 160));
}

/* --------------------------------------------------------------- download */

static char *write_buf[2];        /* one fills from the network while the other is written */

enum { DL_OK, DL_CANCEL, DL_ERROR, DL_WRITE_ERROR };

#define HIST 40                    /* seconds of speed history in the graph */

typedef struct {
    const char *base;              /* <root>/PSP/GAME[/<dest>] */
    const char *folder;            /* name on the server */
    const char *local;             /* folder name on the PSP (the game ID) */
    int index, count;              /* game n of m */
    int file_index, file_count;
    long long total;               /* bytes of the whole game */
    long long files_done;          /* bytes of the files already complete */
    long long session_bytes;       /* bytes received since the game started */
    u64 start;
    char note[64];                 /* retry / waiting message */
    u32 note_color;
    const char *file;              /* file being fetched now */
    long long fdone, fsize;
    float hist[HIST];              /* KB/s per second */
    int hist_n;
    u64 hist_t;
    long long hist_bytes;
    const char *url_prefix;        /* default "/psp/file/" (saves: "/psp/saves/file/") */
    const char *title;             /* shown instead of the name from folder */
    const char *icon_key;          /* icon cache key, default folder */
    int overwrite;                 /* replace existing files even if the size matches */
} Progress;

static void draw_progress_screen(void *ctx)
{
    Progress *p = ctx;
    char a[32], b[32], name[64], id[16], line[96];
    double secs = (now_us() - p->start) / 1000000.0;
    double speed = secs > 1.0 ? p->session_bytes / secs : 0;
    long long done = p->files_done + p->fdone;
    double pct = p->total ? 100.0 * done / p->total : 0;
    double fpct = p->fsize ? 100.0 * p->fdone / p->fsize : 0;
    if (pct > 100)
        pct = 100;

    top_bar("Downloading");
    if (p->title) {
        snprintf(name, sizeof name, "%s", p->title);
        id[0] = 0;
    } else {
        split_name(p->folder, name, sizeof name, id);
    }
    card(10, 36, SCR_W - 20, 208);

    draw_icon(icon_find(p->icon_key ? p->icon_key : p->folder), name, 24, 50);
    int x = 182;
    if (p->count > 1)
        textf(FONT_SMALL, x, 46, CYAN, "GAME %d OF %d", p->index, p->count);
    else
        text(FONT_SMALL, x, 46, CYAN, "DOWNLOADING");
    int y = text_wrap(FONT_BOLD, x, 62, SCR_W - x - 24, 2, WHITE, name);
    snprintf(line, sizeof line, "%s%s%s", id, id[0] && region(id)[0] ? "  -  " : "", region(id));
    if (line[0])
        y = text_wrap(FONT_SMALL, x, y + 2, SCR_W - x - 24, 1, TEXT2, line) - 2;
    snprintf(line, sizeof line, "to %s/%s", p->base, p->local);
    text_fit(FONT_SMALL, x, y + 4, SCR_W - x - 24, DIM, line);

    /* whole game */
    textf(FONT_TITLE, 24, 140, WHITE, "%.1f%%", pct);
    human_size(a, sizeof a, done);
    human_size(b, sizeof b, p->total);
    snprintf(line, sizeof line, "%s of %s", a, b);
    text_right(FONT_BODY, SCR_W - 24, 145, TEXT2, line);
    progress_bar(24, 170, SCR_W - 48, 10, pct, ACCENT, CYAN);

    /* current file */
    if (p->file) {
        snprintf(line, sizeof line, "File %d of %d:  %s", p->file_index, p->file_count, p->file);
        text_fit(FONT_SMALL, 24, 186, SCR_W - 120, DIM, line);
        textf(FONT_SMALL, SCR_W - 60, 186, DIM, "%5.1f%%", fpct);
        progress_bar(24, 203, SCR_W - 48, 4, fpct, RGBA(120, 140, 180, 255), RGBA(170, 190, 230, 255));
    }

    /* speed, time left, and a graph of the last seconds */
    if (speed > 0) {
        int eta = p->total > done ? (int)((p->total - done) / speed) : 0;
        int sx = textf(FONT_BOLD, 24, 214, WHITE, "%.0f KB/s", speed / 1024);
        textf(FONT_BODY, sx + 12, 214, TEXT2, "%d:%02d:%02d left", eta / 3600, eta / 60 % 60, eta % 60);
    } else {
        text(FONT_BODY, 24, 214, TEXT2, "measuring speed...");
    }
    float top = 1;
    for (int i = 0; i < p->hist_n; i++)
        if (p->hist[i] > top)
            top = p->hist[i];
    int gx = SCR_W - 24 - HIST * 4, gh = 22;
    for (int i = 0; i < p->hist_n; i++) {
        int h = (int)(p->hist[i] / top * gh);
        rect(gx + (HIST - p->hist_n + i) * 4, 237 - h, 3, h ? h : 1, alpha(CYAN, 110 + 145 * i / HIST));
    }

    /* retry / waiting note, or the power save tip */
    const char *note = p->note[0] ? p->note : wlan_powersave ? "Faster: Settings > Power Save > WLAN Power Save: Off" : "";
    if (note[0]) {
        u32 nc = p->note[0] ? p->note_color : YELLOW;
        int nw = text_w(FONT_SMALL, note) + 20;
        if (nw > SCR_W - x - 24)
            nw = SCR_W - x - 24;
        rrect(x, 110, nw, 18, 9, alpha(nc, 45));
        text_fit(FONT_SMALL, x + 10, 111, nw - 20, nc, note);
    }
    hint_bar("O:Cancel (finished files are kept, the rest resumes next time)");
}

/* Update the numbers and draw a frame. */
static void draw_progress(Progress *p, const char *file, long long fdone, long long fsize)
{
    u64 t = now_us();
    p->file = file;
    p->fdone = fdone;
    p->fsize = fsize;
    if (!p->hist_t) {
        p->hist_t = t;
        p->hist_bytes = p->session_bytes;
    } else if (t - p->hist_t >= 1000 * 1000) {
        float kbs = (p->session_bytes - p->hist_bytes) / ((t - p->hist_t) / 1e6f) / 1024;
        if (p->hist_n == HIST) {
            memmove(p->hist, p->hist + 1, (HIST - 1) * sizeof *p->hist);
            p->hist_n--;
        }
        p->hist[p->hist_n++] = kbs;
        p->hist_t = t;
        p->hist_bytes = p->session_bytes;
    }
    present();
}

static int cancel_pressed(void)
{
    return (pressed() & PSP_CTRL_CIRCLE) != 0;
}

/* Background Memory Stick writes, so receiving goes on while the stick works. */
typedef struct {
    SceUID fd;
    int pending, pending_len, failed;
} Writer;

static int writer_wait(Writer *w)
{
    if (w->pending) {
        SceInt64 res = 0;
        int r = sceIoWaitAsync(w->fd, &res);
        if (r < 0 || res != w->pending_len) {
            lg("write failed: wait 0x%08X, wrote %d of %d", r, (int)res, w->pending_len);
            w->failed = 1;
        }
        w->pending = 0;
    }
    return w->failed ? -1 : 0;
}

static int writer_put(Writer *w, char *buf, int len)
{
    if (writer_wait(w) < 0)
        return -1;
    int r = sceIoWriteAsync(w->fd, buf, len);
    if (r < 0) {
        lg("write failed: 0x%08X", r);
        w->failed = 1;
        return -1;
    }
    w->pending = 1;
    w->pending_len = len;
    return 0;
}

/* Receive bytes until *have reaches end (one requested piece of the file). */
static int receive(Progress *p, Http *h, SceUID fd, const char *rel, long long size,
                   long long *have, long long end)
{
    Writer w = { .fd = fd };
    int buffered = 0, cur = 0, result = DL_OK, timeouts = 0;
    u64 last_data = now_us(), last_draw = 0;
    while (*have < end) {
        int want = WRITE_BUF - buffered;
        if (want > NET_BUF)
            want = NET_BUF;
        if (want > end - *have)
            want = (int)(end - *have);
        u64 t0 = now_us();
        int r = http_read(h, write_buf[cur] + buffered, want);
        u64 t = now_us();
        if (r == 0) {
            lg("%s: server closed the connection at %lld (piece end %lld)", rel, *have, end);
            result = DL_ERROR;
            break;
        }
        if (r < 0) {
            timeouts++;
            if (t - last_data > STALL_US) {
                lg("%s: no data for %d s at %lld, errno %d, %d empty reads", rel,
                   (int)((t - last_data) / 1000000), *have, h->err, timeouts);
                log_net_memory("at stall");
                result = DL_ERROR;
                break;
            }
            if (t - last_data > 2 * 1000 * 1000) {
                snprintf(p->note, sizeof p->note, "Waiting for data... %d s",
                         (int)((t - last_data) / 1000000));
                p->note_color = YELLOW;
            }
            if (t - t0 < 100 * 1000)     /* error, not a timeout: don't spin */
                sceKernelDelayThread(100 * 1000);
        } else {
            buffered += r;
            *have += r;
            p->session_bytes += r;
            if (t - last_data > 2 * 1000 * 1000) {
                lg("%s: data again after %d s", rel, (int)((t - last_data) / 1000000));
                p->note[0] = 0;
            }
            last_data = t;
        }
        if (buffered >= WRITE_BUF - NET_BUF || (buffered && *have >= end)) {
            if (writer_put(&w, write_buf[cur], buffered) < 0)
                return DL_WRITE_ERROR;
            cur ^= 1;
            buffered = 0;
        }
        if (t - last_draw > 250 * 1000) {
            last_draw = t;
            scePowerTick(PSP_POWER_TICK_ALL);   /* no auto sleep / screen off */
            draw_progress(p, rel, *have, size);
            if (cancel_pressed()) {
                lg("%s: cancelled at %lld", rel, *have);
                result = DL_CANCEL;
                break;
            }
        }
    }
    if (buffered && writer_put(&w, write_buf[cur], buffered) < 0)   /* keep it for resuming */
        return DL_WRITE_ERROR;
    if (writer_wait(&w) < 0)
        return DL_WRITE_ERROR;
    return result;
}

static int download_file(Progress *p, const char *rel, long long size)
{
    char dest[600], part[620], url[900], enc[800], tmp[700];
    /* local/folder are empty for a file that sits on its own, like a UMD dump */
    if (p->local && p->local[0])
        snprintf(dest, sizeof dest, "%s/%s/%s", p->base, p->local, rel);
    else
        snprintf(dest, sizeof dest, "%s/%s", p->base, rel);
    snprintf(part, sizeof part, "%s.part", dest);

    if (p->overwrite) {
        sceIoRemove(part);                      /* never resume another version's file */
    } else if (file_size(dest) == size) {
        lg("%s: already complete", rel);
        p->files_done += size;
        return DL_OK;
    }
    snprintf(tmp, sizeof tmp, "%s", dest);      /* parent folder of the file */
    *strrchr(tmp, '/') = 0;
    mkdirs(tmp);

    long long have = file_size(part);
    if (have < 0 || have > size)
        have = 0;
    lg("%s: %lld bytes, resuming at %lld", rel, size, have);

    if (p->folder && p->folder[0])
        snprintf(tmp, sizeof tmp, "%s/%s", p->folder, rel);
    else
        snprintf(tmp, sizeof tmp, "%s", rel);
    url_encode(tmp, enc, sizeof enc);
    snprintf(url, sizeof url, "%s%s", p->url_prefix ? p->url_prefix : "/psp/file/", enc);

    int failures = 0;
    p->note[0] = 0;
    while (have < size) {
        if (failures) {
            if (failures > RETRIES) {
                lg("%s: giving up after %d failed attempts", rel, failures - 1);
                snprintf(p->note, sizeof p->note, "Download failed - see the log (START menu)");
                p->note_color = RED;
                draw_progress(p, rel, have, size);
                return DL_ERROR;
            }
            snprintf(p->note, sizeof p->note, "Connection lost - retry %d of %d", failures, RETRIES);
            p->note_color = RED;
            for (int i = 0; i < 10 * failures && i < 50; i++) {   /* 1 s, 2 s, ... up to 5 s */
                draw_progress(p, rel, have, size);
                if (cancel_pressed())
                    return DL_CANCEL;
                sceKernelDelayThread(100 * 1000);
            }
        }
        long long to = have + CHUNK - 1;
        if (to >= size)
            to = size - 1;
        draw_progress(p, rel, have, size);
        Http h;
        u64 t0 = now_us();
        lg("%s: asking for %lld-%lld", rel, have, to);   /* last line if connect hangs */
        if (http_open(&h, "GET", url, have, to, NULL, 0) < 0) {
            failures++;
            continue;
        }
        long long end = to + 1;
        if (h.status == 200) {
            lg("%s: server ignored Range, starting over", rel);
            have = 0;
            end = size;
        } else if (h.status != 206) {
            http_close(&h);
            lg("%s: HTTP %d", rel, h.status);
            snprintf(p->note, sizeof p->note, "Server answered HTTP %d", h.status);
            p->note_color = RED;
            draw_progress(p, rel, have, size);
            return DL_ERROR;
        } else if (h.length >= 0 && have + h.length != end) {
            lg("%s: asked %lld-%lld, got %lld bytes", rel, have, to, h.length);
            end = have + h.length;
        }

        SceUID fd = sceIoOpen(part, PSP_O_WRONLY | PSP_O_CREAT | (have ? PSP_O_APPEND : PSP_O_TRUNC), 0777);
        if (fd < 0) {
            http_close(&h);
            lg("%s: cannot open %s: 0x%08X", rel, part, fd);
            snprintf(p->note, sizeof p->note, "Cannot write the file (0x%08X)", fd);
            p->note_color = RED;
            draw_progress(p, rel, have, size);
            return DL_ERROR;
        }
        long long before = have;
        int r = receive(p, &h, fd, rel, size, &have, end);
        sceIoClose(fd);
        http_close(&h);
        int ms = (int)((now_us() - t0) / 1000);
        if (r == DL_WRITE_ERROR) {
            snprintf(p->note, sizeof p->note, "Write failed - Memory Stick full?");
            p->note_color = RED;
            draw_progress(p, rel, have, size);
            return DL_ERROR;
        }
        if (r == DL_CANCEL)
            return DL_CANCEL;
        if (r == DL_OK) {
            if (failures)
                lg("%s: piece %lld-%lld ok after %d retries", rel, before, end - 1, failures);
            failures = 0;
            p->note[0] = 0;
        } else {
            lg("%s: piece %lld-%lld broke after %lld bytes in %d ms", rel, before, end - 1,
               have - before, ms);
            log_net_memory("after closing");
            failures = have > before ? 1 : failures + 1;   /* progress resets the count */
        }
    }
    if (size == 0) {                     /* empty file: just create it */
        SceUID fd = sceIoOpen(part, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (fd >= 0)
            sceIoClose(fd);
    }
    p->files_done += size;
    sceIoRemove(dest);
    if (sceIoRename(part, dest) < 0) {
        /* some firmwares want only the new file name */
        const char *slash = strrchr(dest, '/');
        int r = sceIoRename(part, slash + 1);
        if (r < 0) {
            lg("%s: rename failed 0x%08X", rel, r);
            snprintf(p->note, sizeof p->note, "Cannot rename the .part file");
            p->note_color = RED;
            return DL_ERROR;
        }
    }
    lg("%s: done", rel);
    return DL_OK;
}

static int download_game(Game *g, int index, int count)
{
    char path[640], enc[600], a[32], b[32], base[300], local[64];
    int status;
    game_base(base, sizeof base, cfg_dest);
    local_name(g->folder, local, sizeof local);
    lg("== game %d/%d: %s -> %s/%s", index, count, g->folder, base, local);

    Progress p = { .base = base, .folder = g->folder, .local = local, .index = index, .count = count };
    p.start = now_us();
    snprintf(p.note, sizeof p.note, "Getting the file list...");
    p.note_color = TEXT2;
    push_layer(draw_progress_screen, &p, 1);
    icon_fetch(g->folder);
    draw_progress(&p, NULL, 0, 0);

    int result = DL_ERROR;
    char *list = NULL;
    long long avail = free_space();
    if (avail >= 0 && avail < g->size) {
        human_size(a, sizeof a, g->size);
        human_size(b, sizeof b, avail);
        snprintf(path, sizeof path, "Needs %s, only %s free.", a, b);
        lg("not enough space: %s", path);
        toast[0] = 0;
        message(RED, "Not enough space", g->folder, path, "X:OK", PSP_CTRL_CROSS);
        goto out;
    }

    url_encode(g->folder, enc, sizeof enc);
    snprintf(path, sizeof path, "/psp/files/%s", enc);
    list = http_text("GET", path, NULL, 0, &status);
    if (!list || status != 200) {
        snprintf(path, sizeof path, "Cannot get the file list (HTTP %d).", status);
        toast[0] = 0;
        message(RED, "Download failed", g->folder, path, "X:OK", PSP_CTRL_CROSS);
        goto out;
    }
    for (char *c = list; *c; ) {               /* total size and file count first */
        char *tab_ch = strchr(c, '\t'), *nl = strchr(c, '\n');
        if (!tab_ch || !nl)
            break;
        p.total += atoll(tab_ch + 1);
        p.file_count++;
        c = nl + 1;
    }
    p.note[0] = 0;
    p.start = now_us();

    result = DL_OK;
    char *save;
    for (char *line = strtok_r(list, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *tab_ch = strchr(line, '\t');
        if (!tab_ch)
            continue;
        *tab_ch = 0;
        p.file_index++;
        if (strstr(line, "..") || line[0] == '/')
            continue;
        result = download_file(&p, line, atoll(tab_ch + 1));
        if (result != DL_OK)
            break;
    }
    double secs = (now_us() - p.start) / 1e6;
    lg("== game %s: %s, %lld bytes in %.0f s (%.0f KB/s)", g->folder,
       result == DL_OK ? "done" : result == DL_CANCEL ? "cancelled" : "FAILED",
       p.session_bytes, secs, secs > 0 ? p.session_bytes / secs / 1024 : 0);
    if (result == DL_OK) {
        add_installed(local);
        qsort(inst, inst_count, sizeof *inst, cmp_name);
    }
    g->installed = -1;
    g->marked = 0;
    send_log();                                /* so the server log shows what happened */
    toast[0] = 0;
    if (result == DL_ERROR)
        message(RED, "Download stopped", p.note[0] ? p.note : "See the log.",
                "Start it again to resume.", "X:OK", PSP_CTRL_CROSS);
out:
    free(list);
    toast[0] = 0;
    pop_layer();
    return result;
}

/* --------------------------------------------------------------- keyboard */

static const char keys[] = "ABCDEFGHIJKLMNOPQRS" "TUVWXYZ0123456789 -";
#define KEY_ROW 19

typedef struct {
    const char *title;
    char *buf;
    int key, lower, live_search;
    float kx, ky;                 /* animated highlight */
} Keyboard;

static void draw_keyboard(void *ctx)
{
    Keyboard *k = ctx;
    top_bar(k->title);

    /* text field with a blinking caret */
    rrect(16, 38, SCR_W - 32, 30, 8, RGBA(0, 0, 0, 110));
    rrect(16, 38, SCR_W - 32, 30, 8, alpha(ACCENT, 40));
    int x = text(FONT_BODY, 28, 43, DIM, k->live_search ? "Search:" : "Name:") + 8;
    x = text_fit(FONT_BOLD, x, 43, SCR_W - x - 50, WHITE, k->buf);
    if ((int)(anim_t * 2) % 2 == 0)
        rect(x + 1, 44, 2, 18, CYAN);

    if (k->live_search) {
        textf(FONT_SMALL, 20, 74, DIM, "%d of %d games match", view_count, game_count);
        for (int i = 0; i < view_count && i < 4; i++) {
            char name[64], id[16];
            split_name(games[view[i]].folder, name, sizeof name, id);
            text_fit(FONT_BODY, 28, 90 + i * 18, 330, WHITE, name);
            text_right(FONT_SMALL, SCR_W - 28, 92 + i * 18, DIM, id);
        }
    }

    /* keys: 2 rows of 19 */
    const int kw = 22, kh = 26, gap = 2, x0 = (SCR_W - KEY_ROW * (kw + gap)) / 2, y0 = 168;
    ease(&k->kx, (float)(k->key % KEY_ROW));
    ease(&k->ky, (float)(k->key / KEY_ROW));
    for (int i = 0; i < 2 * KEY_ROW; i++) {
        int kx = x0 + (i % KEY_ROW) * (kw + gap), ky = y0 + (i / KEY_ROW) * (kh + gap);
        rrect(kx, ky, kw, kh, 5, RGBA(255, 255, 255, 22));
    }
    rrect(x0 + (int)(k->kx * (kw + gap)) - 1, y0 + (int)(k->ky * (kh + gap)) - 1, kw + 2, kh + 2, 6, ACCENT);
    for (int i = 0; i < 2 * KEY_ROW; i++) {
        char c[2] = { keys[i], 0 };
        if (k->lower)
            c[0] = tolower((unsigned char)c[0]);
        int kx = x0 + (i % KEY_ROW) * (kw + gap), ky = y0 + (i / KEY_ROW) * (kh + gap);
        if (keys[i] == ' ')
            rect(kx + 6, ky + 17, kw - 12, 2, WHITE);
        else
            text_center(FONT_BOLD, kx + kw / 2, ky + 4, WHITE, c);
    }
    text_center(FONT_SMALL, SCR_W / 2, y0 + 2 * (kh + gap) + 2, DIM,
                k->lower ? "lower case  (L: upper case)" : "UPPER CASE  (L: lower case)");
    hint_bar(k->live_search ? "X:Type|[]:Delete|/\\:Clear|L:Case|O:Done"
                            : "X:Type|[]:Delete|/\\:Clear|L:Case|START:OK|O:Cancel");
}

/*
 * On-screen keyboard editing buf. With live_search the game list is filtered
 * by buf while typing. Returns 1 when confirmed (START, or O in search mode,
 * which keeps the text), 0 when cancelled with O.
 */
static int keyboard(const char *title, char *buf, int size, int live_search)
{
    static int key = 0, lower = 0;
    Keyboard k = { title, buf, key, lower, live_search, (float)(key % KEY_ROW), (float)(key / KEY_ROW) };
    push_layer(draw_keyboard, &k, 1);
    int result;
    for (;;) {
        if (live_search)
            build_view();
        u32 b = wait_button(REPEAT_MASK | PSP_CTRL_LTRIGGER | PSP_CTRL_CROSS | PSP_CTRL_SQUARE |
                            PSP_CTRL_TRIANGLE | PSP_CTRL_CIRCLE | PSP_CTRL_START);
        int len = strlen(buf), n = sizeof keys - 1;
        if (b & PSP_CTRL_LEFT) k.key = (k.key + n - 1) % n;
        if (b & PSP_CTRL_RIGHT) k.key = (k.key + 1) % n;
        if (b & (PSP_CTRL_UP | PSP_CTRL_DOWN)) k.key = (k.key + KEY_ROW) % (2 * KEY_ROW);
        if (b & PSP_CTRL_LTRIGGER) k.lower ^= 1;
        if ((b & PSP_CTRL_CROSS) && len < size - 1) {
            buf[len] = k.lower ? tolower((unsigned char)keys[k.key]) : keys[k.key];
            buf[len + 1] = 0;
        }
        if ((b & PSP_CTRL_SQUARE) && len > 0)
            buf[len - 1] = 0;
        if (b & PSP_CTRL_TRIANGLE)
            buf[0] = 0;
        if (b & PSP_CTRL_START) { result = 1; break; }
        if (b & PSP_CTRL_CIRCLE) { result = live_search; break; }
    }
    key = k.key;
    lower = k.lower;
    pop_layer();
    return result;
}

static void search(void)
{
    load_all();
    keyboard("Search", query, sizeof query, 1);
    lg("search \"%s\": %d matches", query, view_count);
    build_view();
}

/* ------------------------------------------------------------ destination */

/* Choose the download folder: PSP/GAME, a category folder, or a new one.
 * Returns 0 if cancelled. The choice is saved in settings.txt. */
static int choose_dest(void)
{
    char items[16][48], name[64];
    int sel = 0;
    for (;;) {
        int n = 0, shown = 0;
        snprintf(items[n++], sizeof items[0], "PSP/GAME");
        for (int i = 0; i < cat_count && shown < 14; i++, shown++)
            snprintf(items[n++], sizeof items[0], "PSP/GAME/%.38s", cats[i]);
        snprintf(items[n++], sizeof items[0], "+ New folder...");
        for (int i = 0; i < shown; i++)
            if (!strcasecmp(cats[i], cfg_dest))
                sel = i + 1;
        int c = menu("Download to", items, n, sel);
        if (c < 0)
            return 0;
        if (c == 0) {
            cfg_dest[0] = 0;
        } else if (c < n - 1) {
            snprintf(cfg_dest, sizeof cfg_dest, "%s", cats[c - 1]);
        } else {
            name[0] = 0;
            if (!keyboard("New folder in PSP/GAME", name, sizeof name, 0))
                continue;
            trim(name);
            if (!name[0] || !strcmp(name, ".") || !strcmp(name, ".."))
                continue;
            char base[300];
            snprintf(cfg_dest, sizeof cfg_dest, "%s", name);
            game_base(base, sizeof base, cfg_dest);
            sceIoMkdir(base, 0777);
            int known = 0;
            for (int i = 0; i < cat_count; i++)
                known |= !strcasecmp(cats[i], name);
            if (!known && cat_count < MAX_CATS)
                snprintf(cats[cat_count++], sizeof cats[0], "%s", name);
        }
        lg("download folder: PSP/GAME%s%s", cfg_dest[0] ? "/" : "", cfg_dest);
        save_settings();
        return 1;
    }
}

/* -------------------------------------------------------------- log, tools */

static void send_log_box(void)
{
    set_toast(CYAN, "Sending the log...");
    present();
    int st = send_log();
    toast[0] = 0;
    message(st == 200 ? GREEN : RED, "Send log",
            st == 200 ? "Sent: see psp-client.log next to webserver.py." : "Sending failed.",
            st == 200 ? "" : "Check the connection.", "X:OK", PSP_CTRL_CROSS);
}

#define LOG_VIEW_LINES 15

typedef struct { int scroll, xoff; } LogView;

static void draw_log(void *ctx)
{
    LogView *lv = ctx;
    int avail = log_total < LOG_LINES ? log_total : LOG_LINES;
    int first = log_total - avail;
    top_bar("Log");
    textf(FONT_SMALL, 12, 32, DIM, "pspdl.log - newest at the bottom - %d lines", avail);
    rrect(6, 48, SCR_W - 12, LOG_VIEW_LINES * 13 + 6, 6, RGBA(0, 0, 0, 120));
    clip(10, 48, SCR_W - 20, LOG_VIEW_LINES * 13 + 6);
    int top = first + avail - LOG_VIEW_LINES - lv->scroll;
    for (int i = 0; i < LOG_VIEW_LINES; i++) {
        int n = top + i;
        if (n < first || n >= log_total)
            continue;
        const char *t = log_ring[n % LOG_LINES];
        int len = strlen(t);
        u32 color = strstr(t, "fail") || strstr(t, "FAIL") || strstr(t, "broke") ||
                    strstr(t, "no data") || strstr(t, "closed") ? RED :
                    strstr(t, "==") ? CYAN : TEXT2;
        text(FONT_SMALL, 12, 49 + i * 13, color, lv->xoff < len ? t + lv->xoff : "");
    }
    no_clip();
    hint_bar("UP/DOWN:Scroll|LEFT/RIGHT:Side|X:Send to server|O:Back");
}

static void view_log(void)
{
    LogView lv = { 0, 0 };
    push_layer(draw_log, &lv, 1);
    for (;;) {
        int avail = log_total < LOG_LINES ? log_total : LOG_LINES;
        int max_scroll = avail > LOG_VIEW_LINES ? avail - LOG_VIEW_LINES : 0;
        if (lv.scroll > max_scroll) lv.scroll = max_scroll;
        if (lv.scroll < 0) lv.scroll = 0;
        u32 b = wait_button(REPEAT_MASK | PSP_CTRL_CROSS | PSP_CTRL_CIRCLE | PSP_CTRL_START);
        if (b & PSP_CTRL_UP) lv.scroll++;
        if (b & PSP_CTRL_DOWN) lv.scroll--;
        if (b & PSP_CTRL_LEFT) lv.xoff = lv.xoff >= 40 ? lv.xoff - 40 : 0;
        if (b & PSP_CTRL_RIGHT) lv.xoff = lv.xoff + 40 < LOG_W ? lv.xoff + 40 : lv.xoff;
        if (b & PSP_CTRL_CROSS)
            send_log_box();
        if (b & (PSP_CTRL_CIRCLE | PSP_CTRL_START))
            break;
    }
    pop_layer();
}

typedef struct { long long got, total; u64 t0; } SpeedTest;

static void draw_speed(void *ctx)
{
    SpeedTest *s = ctx;
    double secs = (now_us() - s->t0) / 1e6;
    top_bar("Network speed test");
    card(40, 60, SCR_W - 80, 150);
    text_center(FONT_SMALL, SCR_W / 2, 72, DIM, "8 MB from the server's memory - no disk on either side");
    char line[48];
    snprintf(line, sizeof line, "%.0f KB/s", secs > 0.2 ? s->got / secs / 1024 : 0);
    text_center(FONT_TITLE, SCR_W / 2, 100, WHITE, line);
    progress_bar(70, 140, SCR_W - 140, 10, 100.0 * s->got / s->total, ACCENT, CYAN);
    textf(FONT_SMALL, 70, 158, TEXT2, "%lld of %lld KB", s->got / 1024, s->total / 1024);
    hint_bar("O:Stop");
}

/* Download bytes from server memory (no disk on either side). */
static void speed_test(void)
{
    SpeedTest s = { 0, 8 * 1024 * 1024, now_us() };
    char msg[64], msg2[96];
    Http h;
    push_layer(draw_speed, &s, 1);
    present();
    lg("speed test: start");
    u64 last = s.t0, last_draw = 0;
    int ok = 0;
    if (http_open(&h, "GET", "/psp/speedtest?bytes=8388608", 0, -1, NULL, 0) == 0) {
        if (h.status != 200)
            lg("speed test: HTTP %d (update webserver.py?)", h.status);
        while (h.status == 200) {
            int r = http_read(&h, write_buf[0], NET_BUF);
            u64 t = now_us();
            if (r == 0)
                break;
            if (r < 0) {
                if (t - last > STALL_US) {
                    lg("speed test: no data for %d s at %lld, errno %d", STALL_US / 1000000, s.got, h.err);
                    break;
                }
                continue;
            }
            s.got += r;
            last = t;
            if (t - last_draw > 100 * 1000) {
                last_draw = t;
                present();
                if (cancel_pressed())
                    break;
            }
        }
        ok = s.got == s.total;
        http_close(&h);
    }
    double secs = (now_us() - s.t0) / 1e6;
    snprintf(msg, sizeof msg, "%.0f KB/s  (%lld KB in %.1f s)", secs > 0 ? s.got / secs / 1024 : 0,
             s.got / 1024, secs);
    snprintf(msg2, sizeof msg2, "%s", !ok ? "The transfer broke off." :
             wlan_powersave ? "WLAN Power Save is ON: turning it off is faster." : "");
    lg("speed test: %s %s", msg, ok ? "" : "(broke off)");
    send_log();
    message(ok ? GREEN : RED, "Speed test", msg, msg2, "X:OK", PSP_CTRL_CROSS);
    pop_layer();
}

/* ---------------------------------------------------------------- browser */

#define LIST_X 8
#define LIST_Y 60
#define LIST_W 292
#define ROW_H 22
#define LIST_ROWS 8
#define PANEL_X 308

enum { ACT_NONE, ACT_RELOAD };

/* START menu; returns ACT_RELOAD when the list must be fetched again. */
/* ------------------------------------------------------------------ saves */

/*
 * Save manager: back up <root>/PSP/SAVEDATA/<dir> to the server (each change
 * is kept as a new version there), restore any version, and copy saves from
 * the server's library (e.g. 100% saves uploaded on the web page).
 *
 * Server side (webserver.py + savestore.py):
 *   GET  /psp/saves/list                 B|L \t path \t dir \t id \t versions \t stamp \t size \t title \t save title \t detail \t note
 *   GET  /psp/saves/versions/<dir>       stamp \t size \t detail
 *   GET  /psp/saves/files/<path>, /psp/saves/file/<path>/<file>, /psp/saves/icon/<path>
 *   POST /psp/saves/begin/<dir> -> token, put/<token>/<file> (body), commit/<token>
 */
enum { SV_LOCAL, SV_BACKUP, SV_LIBRARY };

typedef struct {
    char kind;                   /* SV_* */
    char marked, on_psp, backed_up;
    int versions;
    long long size;
    char dir[48];                /* folder in PSP/SAVEDATA */
    char game_id[12];
    char title[80];              /* game title (PARAM.SFO TITLE) */
    char stitle[80];             /* SAVEDATA_TITLE */
    char detail[128];            /* SAVEDATA_DETAIL */
    char note[84];               /* library note */
    char stamp[24];              /* backup version / date added */
    char path[160];              /* on the server; also the icon cache key */
} Save;

static Save *saves;
static int save_count, save_cap;
static int *sview, sview_count;
static int stab = SV_LOCAL;

static Save *save_add(void)
{
    if (save_count == save_cap) {
        int cap = save_cap ? save_cap * 2 : 64;
        Save *n = realloc(saves, cap * sizeof *n);
        if (!n)
            return NULL;
        saves = n;
        save_cap = cap;
    }
    Save *s = &saves[save_count++];
    memset(s, 0, sizeof *s);
    return s;
}

/* Keys of save icons point into saves[]: forget them before it changes. */
static void save_icons_forget(void)
{
    for (int i = 0; i < ICON_SLOTS; i++)
        if (icons[i].key && saves && icons[i].key >= (const char *)saves &&
            icons[i].key < (const char *)(saves + save_cap))
            icons[i].key = NULL;
}

/* TITLE, SAVEDATA_TITLE and SAVEDATA_DETAIL from a PARAM.SFO file. */
/* One text value out of a PARAM.SFO already in memory; 1 if it was there. */
static int sfo_string(const unsigned char *buf, int n, const char *key, char *out, int dn)
{
    if (n < 20 || memcmp(buf, "\0PSF", 4))
        return 0;
    u32 key_start = get32(buf + 8), data_start = get32(buf + 12), count = get32(buf + 16);
    for (u32 i = 0; i < count && 20 + i * 16 + 16 <= (u32)n; i++) {
        const unsigned char *e = buf + 20 + i * 16;
        u32 koff = key_start + (e[0] | e[1] << 8), fmt = e[2] | e[3] << 8;
        u32 len = get32(e + 4), off = data_start + get32(e + 12);
        if (koff >= (u32)n || off + len > (u32)n || fmt != 0x0204)
            continue;
        if (strcmp((const char *)buf + koff, key))
            continue;
        int c = len < (u32)dn - 1 ? (int)len : dn - 1;
        memcpy(out, buf + off, c);
        out[c] = 0;
        for (char *p = out; *p; p++)          /* one line */
            if (*p == '\n' || *p == '\r' || *p == '\t')
                *p = ' ';
        return 1;
    }
    return 0;
}

/* Read a PARAM.SFO into buf; returns the bytes read (<= 0 if it is not there). */
static int read_sfo_file(const char *path, unsigned char *buf, int size)
{
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0)
        return 0;
    int n = sceIoRead(fd, buf, size);
    sceIoClose(fd);
    return n;
}

static void read_sfo(const char *path, Save *s)
{
    static unsigned char buf[8192];
    int n = read_sfo_file(path, buf, sizeof buf);
    if (n <= 0)
        return;
    sfo_string(buf, n, "TITLE", s->title, sizeof s->title);
    sfo_string(buf, n, "SAVEDATA_TITLE", s->stitle, sizeof s->stitle);
    sfo_string(buf, n, "SAVEDATA_DETAIL", s->detail, sizeof s->detail);
}

static void savedata_dir(char *out, size_t n)
{
    snprintf(out, n, "%s/PSP/SAVEDATA", cfg_root);
}

static long long dir_size(const char *path)
{
    long long total = 0;
    SceUID d = sceIoDopen(path);
    if (d < 0)
        return 0;
    SceIoDirent e;
    memset(&e, 0, sizeof e);
    while (sceIoDread(d, &e) > 0) {
        if (!FIO_S_ISDIR(e.d_stat.st_mode))
            total += e.d_stat.st_size;
        memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
    return total;
}

static void scan_local_saves(void)
{
    char base[64], path[200];
    savedata_dir(base, sizeof base);
    SceUID d = sceIoDopen(base);
    if (d < 0)
        return;
    SceIoDirent e;
    memset(&e, 0, sizeof e);
    while (sceIoDread(d, &e) > 0) {
        if (FIO_S_ISDIR(e.d_stat.st_mode) && e.d_name[0] != '.' && strlen(e.d_name) < 48) {
            Save *s = save_add();
            if (!s)
                break;
            s->kind = SV_LOCAL;
            s->on_psp = 1;
            snprintf(s->dir, sizeof s->dir, "%s", e.d_name);
            snprintf(s->game_id, sizeof s->game_id, "%.9s", e.d_name);
            snprintf(path, sizeof path, "%s/%s", base, e.d_name);
            s->size = dir_size(path);
            snprintf(path, sizeof path, "%s/%s/PARAM.SFO", base, e.d_name);
            read_sfo(path, s);
        }
        memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
}

static Save *find_save(int kind, const char *dir)
{
    for (int i = 0; i < save_count; i++)
        if (saves[i].kind == kind && !strcmp(saves[i].dir, dir))
            return &saves[i];
    return NULL;
}

/* Split a tab-separated line in place. */
static int split_tabs(char *line, char **f, int max)
{
    int n = 0;
    f[n++] = line;
    for (char *p = line; *p && n < max; p++)
        if (*p == '\t') {
            *p = 0;
            f[n++] = p + 1;
        }
    return n;
}

static int cmp_save(const void *a, const void *b)
{
    const Save *x = &saves[*(const int *)a], *y = &saves[*(const int *)b];
    int c = strcasecmp(x->title[0] ? x->title : x->dir, y->title[0] ? y->title : y->dir);
    return c ? c : strcmp(x->dir, y->dir);
}

static void build_save_view(void)
{
    free(sview);
    sview = malloc((save_count + 1) * sizeof *sview);
    sview_count = 0;
    for (int i = 0; sview && i < save_count; i++)
        if (saves[i].kind == stab)
            sview[sview_count++] = i;
    if (sview)
        qsort(sview, sview_count, sizeof *sview, cmp_save);
}

/* Local saves + the server's list. Returns 0, or -1 if the server failed. */
static int load_saves(void)
{
    save_icons_forget();
    save_count = 0;
    scan_local_saves();
    int status, result = 0;
    char *list = http_text("GET", "/psp/saves/list", NULL, 0, &status);
    if (!list || status != 200) {
        lg("saves: list failed, HTTP %d", status);
        result = -1;
    } else {
        char *save_ptr;
        for (char *line = strtok_r(list, "\n", &save_ptr); line; line = strtok_r(NULL, "\n", &save_ptr)) {
            char *f[11];
            int nf = split_tabs(line, f, 11);
            if (nf < 10 || (f[0][0] != 'B' && f[0][0] != 'L'))
                continue;
            Save *s = save_add();
            if (!s)
                break;
            s->kind = f[0][0] == 'B' ? SV_BACKUP : SV_LIBRARY;
            snprintf(s->path, sizeof s->path, "%s", f[1]);
            snprintf(s->dir, sizeof s->dir, "%s", f[2]);
            snprintf(s->game_id, sizeof s->game_id, "%s", f[3]);
            s->versions = atoi(f[4]);
            snprintf(s->stamp, sizeof s->stamp, "%s", f[5]);
            s->size = atoll(f[6]);
            snprintf(s->title, sizeof s->title, "%s", f[7]);
            snprintf(s->stitle, sizeof s->stitle, "%s", f[8]);
            snprintf(s->detail, sizeof s->detail, "%s", f[9]);
            if (nf >= 11)
                snprintf(s->note, sizeof s->note, "%s", f[10]);
        }
    }
    free(list);
    for (int i = 0; i < save_count; i++) {
        Save *s = &saves[i];
        if (s->kind == SV_LOCAL)
            s->backed_up = find_save(SV_BACKUP, s->dir) != NULL;
        else
            s->on_psp = find_save(SV_LOCAL, s->dir) != NULL;
    }
    build_save_view();
    return result;
}

/* 20261219-153000 -> 19.12.2026 15:30 */
static void stamp_text(const char *st, char *out, size_t n)
{
    if (strlen(st) >= 15 && st[8] == '-')
        snprintf(out, n, "%.2s.%.2s.%.4s %.2s:%.2s", st + 6, st + 4, st, st + 9, st + 11);
    else
        snprintf(out, n, "%s", st);
}

/* --- backup --- */

typedef struct {
    const char *title, *what;
    int index, count;
} BusyBox;

static void draw_busy(void *ctx)
{
    BusyBox *b = ctx;
    dim_screen(1);
    int w = 360, h = 96, x = (SCR_W - w) / 2, y = (SCR_H - h) / 2 - 8;
    rrect(x, y, w, h, 10, RGBA(22, 30, 52, 250));
    rrect(x, y, w, 4, 2, ACCENT);
    text_fit(FONT_TITLE, x + 16, y + 12, w - 60, WHITE, b->title);
    spinner(x + w - 24, y + 24, 8, CYAN);
    if (b->what)
        text_fit(FONT_BODY, x + 16, y + 46, w - 32, TEXT2, b->what);
    if (b->count > 1) {
        progress_bar(x + 16, y + 74, w - 32, 6, 100.0 * b->index / b->count, ACCENT, CYAN);
    }
}

/* Upload one save folder as a new backup version.
 * 1 = saved, 0 = unchanged, -1 = error (message in err). */
static int backup_save(const char *dir, BusyBox *box, char *err, size_t errn)
{
    char base[64], path[300], url[640], enc[300], fname[256];
    int status;
    savedata_dir(base, sizeof base);
    snprintf(path, sizeof path, "%s/%s", base, dir);
    lg("saves: backing up %s", dir);

    url_encode(dir, enc, sizeof enc);
    snprintf(url, sizeof url, "/psp/saves/begin/%s", enc);
    char *token = http_text("POST", url, "", 0, &status);
    if (!token || status != 200) {
        snprintf(err, errn, "Server: HTTP %d", status);
        free(token);
        return -1;
    }
    trim(token);

    int result = -1, files = 0;
    SceUID d = sceIoDopen(path);
    if (d < 0) {
        snprintf(err, errn, "Cannot open %s", dir);
        goto out;
    }
    SceIoDirent e;
    memset(&e, 0, sizeof e);
    while (sceIoDread(d, &e) > 0) {
        if (FIO_S_ISDIR(e.d_stat.st_mode) || e.d_name[0] == '.') {
            memset(&e, 0, sizeof e);
            continue;
        }
        snprintf(fname, sizeof fname, "%s", e.d_name);
        long long size = e.d_stat.st_size;
        memset(&e, 0, sizeof e);
        if (size > 64LL * 1024 * 1024) {
            snprintf(err, errn, "%.60s is too big", fname);
            sceIoDclose(d);
            goto out;
        }
        if (box) {
            box->what = fname;
            present();
        }
        char *data = malloc(size > 0 ? size : 1);
        snprintf(url, sizeof url, "%s/%s", path, fname);
        SceUID fd = data ? sceIoOpen(url, PSP_O_RDONLY, 0) : -1;
        int got = fd >= 0 ? sceIoRead(fd, data, size) : -1;
        if (fd >= 0)
            sceIoClose(fd);
        if (got != size) {
            free(data);
            snprintf(err, errn, "Cannot read %.60s", fname);
            sceIoDclose(d);
            goto out;
        }
        url_encode(fname, enc, sizeof enc);
        snprintf(url, sizeof url, "/psp/saves/put/%s/%s", token, enc);
        char *r = http_text("POST", url, data, size, &status);
        free(data);
        free(r);
        if (status != 200) {
            snprintf(err, errn, "Upload of %.60s failed (HTTP %d)", fname, status);
            sceIoDclose(d);
            goto out;
        }
        files++;
    }
    sceIoDclose(d);

    snprintf(url, sizeof url, "/psp/saves/commit/%s", token);
    char *r = http_text("POST", url, "", 0, &status);
    if (r && status == 200) {
        result = !strncmp(r, "unchanged", 9) ? 0 : 1;
        lg("saves: %s: %d files, %s", dir, files, result ? "saved" : "unchanged");
    } else {
        snprintf(err, errn, "Server: HTTP %d", status);
    }
    free(r);
out:
    free(token);
    if (result < 0)
        lg("saves: backup of %s failed: %s", dir, err);
    return result;
}

/* Back up several local saves; shows a box and a summary. */
static void backup_saves(int *idx, int n)
{
    BusyBox box = { "Backing up saves", NULL, 0, n };
    push_layer(draw_busy, &box, 0);
    int saved = 0, same = 0, failed = 0;
    char err[120] = "", first_err[160] = "";
    for (int i = 0; i < n; i++) {
        Save *s = &saves[idx[i]];
        box.index = i;
        box.what = s->dir;
        present();
        int r = backup_save(s->dir, &box, err, sizeof err);
        if (r > 0) saved++;
        else if (r == 0) same++;
        else {
            failed++;
            if (!first_err[0])
                snprintf(first_err, sizeof first_err, "%s: %s", s->dir, err);
        }
        s->marked = 0;
        if (cancel_pressed())
            break;
    }
    pop_layer();
    send_log();
    char l1[96];
    snprintf(l1, sizeof l1, "%d saved, %d unchanged%s", saved, same, failed ? "" : ".");
    if (failed) {
        char l1b[120];
        snprintf(l1b, sizeof l1b, "%s, %d failed.", l1, failed);
        message(RED, "Backup finished with errors", l1b, first_err, "X:OK", PSP_CTRL_CROSS);
    } else {
        message(GREEN, "Backup finished", l1, "Unchanged saves are not stored again.", "X:OK", PSP_CTRL_CROSS);
    }
}

/* --- restore / copy to the PSP --- */

/* Download server save version `path` into PSP/SAVEDATA/<dir>, replacing it. */
static int restore_save(Save *s, const char *path)
{
    char base[64], local_dir[200], url[400], enc[300], err[120];
    int status;
    savedata_dir(base, sizeof base);
    snprintf(local_dir, sizeof local_dir, "%s/%s", base, s->dir);

    Save *local = find_save(SV_LOCAL, s->dir);
    if (local) {
        char l2[220];
        snprintf(l2, sizeof l2, "%s%s%s", local->stitle, local->detail[0] ? " - " : "", local->detail);
        if (message(YELLOW, "Replace the save on this PSP?",
                    "It is backed up to the server first, so you can go back to it.", l2,
                    "X:Replace|O:Cancel", PSP_CTRL_CROSS | PSP_CTRL_CIRCLE) & PSP_CTRL_CIRCLE)
            return DL_CANCEL;
        BusyBox box = { "Backing up the current save", s->dir, 0, 1 };
        push_layer(draw_busy, &box, 0);
        int r = backup_save(s->dir, &box, err, sizeof err);
        pop_layer();
        if (r < 0 && message(RED, "Backup failed", err, "Replace the save anyway?",
                             "X:Replace|O:Cancel", PSP_CTRL_CROSS | PSP_CTRL_CIRCLE) & PSP_CTRL_CIRCLE)
            return DL_CANCEL;
    }

    url_encode(path, enc, sizeof enc);
    snprintf(url, sizeof url, "/psp/saves/files/%s", enc);
    char *list = http_text("GET", url, NULL, 0, &status);
    if (!list || status != 200) {
        free(list);
        snprintf(err, sizeof err, "Cannot get the file list (HTTP %d).", status);
        message(RED, "Copy failed", s->dir, err, "X:OK", PSP_CTRL_CROSS);
        return DL_ERROR;
    }

    char title[96];
    snprintf(title, sizeof title, "%s", s->title[0] ? s->title : s->dir);
    Progress p = { .base = base, .folder = path, .local = s->dir, .index = 1, .count = 1,
                   .url_prefix = "/psp/saves/file/", .title = title, .icon_key = s->path,
                   .overwrite = 1 };
    p.start = now_us();
    push_layer(draw_progress_screen, &p, 1);
    for (char *c = list; *c; ) {
        char *t = strchr(c, '\t'), *nl = strchr(c, '\n');
        if (!t || !nl)
            break;
        p.total += atoll(t + 1);
        p.file_count++;
        c = nl + 1;
    }
    mkdirs(local_dir);
    int result = DL_OK;
    char names[64][64];
    int name_count = 0;
    char *save_ptr;
    for (char *line = strtok_r(list, "\n", &save_ptr); line && result == DL_OK;
         line = strtok_r(NULL, "\n", &save_ptr)) {
        char *t = strchr(line, '\t');
        if (!t)
            continue;
        *t = 0;
        p.file_index++;
        if (strstr(line, "..") || line[0] == '/')
            continue;
        if (name_count < 64)
            snprintf(names[name_count++], sizeof names[0], "%s", line);
        result = download_file(&p, line, atoll(t + 1));
    }
    free(list);
    pop_layer();

    if (result == DL_OK) {
        /* files of the old save that the new one does not have */
        SceUID d = sceIoDopen(local_dir);
        if (d >= 0) {
            SceIoDirent e;
            memset(&e, 0, sizeof e);
            while (sceIoDread(d, &e) > 0) {
                int keep = FIO_S_ISDIR(e.d_stat.st_mode);
                for (int i = 0; !keep && i < name_count; i++)
                    keep = !strcmp(names[i], e.d_name);
                if (!keep) {
                    char old[480];
                    snprintf(old, sizeof old, "%s/%s", local_dir, e.d_name);
                    lg("saves: removing old file %s", old);
                    sceIoRemove(old);
                }
                memset(&e, 0, sizeof e);
            }
            sceIoDclose(d);
        }
        lg("saves: %s -> %s done", path, local_dir);
    } else if (result == DL_ERROR) {
        message(RED, "Copy failed", p.note[0] ? p.note : "See the log.", NULL, "X:OK", PSP_CTRL_CROSS);
    }
    send_log();
    return result;
}

/* Pick a backup version: returns 0 and fills path, or -1. */
static int choose_version(Save *s, char *path, size_t n)
{
    if (s->versions <= 1) {
        snprintf(path, n, "%s", s->path);
        return 0;
    }
    char url[200], enc[120];
    int status;
    url_encode(s->dir, enc, sizeof enc);
    snprintf(url, sizeof url, "/psp/saves/versions/%s", enc);
    char *list = http_text("GET", url, NULL, 0, &status);
    if (!list || status != 200) {
        free(list);
        return -1;
    }
    static char items[30][48];
    static char stamps[30][24];
    int count = 0;
    char *save_ptr;
    for (char *line = strtok_r(list, "\n", &save_ptr); line && count < 30;
         line = strtok_r(NULL, "\n", &save_ptr)) {
        char *f[3], when[24];
        if (split_tabs(line, f, 3) < 2)
            continue;
        snprintf(stamps[count], sizeof stamps[0], "%s", f[0]);
        stamp_text(f[0], when, sizeof when);
        snprintf(items[count], sizeof items[0], "%s%s  %.24s", when, count == 0 ? " (newest)" : "",
                 count == 0 ? "" : f[2] ? f[2] : "");
        count++;
    }
    free(list);
    if (!count)
        return -1;
    int sel = menu("Which backup?", items, count, 0);
    if (sel < 0)
        return -1;
    snprintf(path, n, "backups/%s/%s", s->dir, stamps[sel]);
    return 0;
}

/* --- screen --- */

typedef struct {
    int sel, top;
    float hl;
    int load_failed;
} SaveBrowser;

static void draw_saves(void *ctx)
{
    SaveBrowser *br = ctx;
    char line[200], sz[32], when[24];
    int counts[3] = { 0, 0, 0 }, marked = 0;
    for (int i = 0; i < save_count; i++) {
        counts[(int)saves[i].kind]++;
        marked += saves[i].marked;
    }
    top_bar("Saves");

    static const char *names[3] = { "On this PSP", "Backups", "100% saves" };
    int x = LIST_X;
    x += button_glyph(x, 43, "L") + 6;
    for (int i = 0; i < 3; i++) {
        snprintf(line, sizeof line, "%s  %d", names[i], counts[i]);
        int w = text_w(FONT_SMALL, line) + 18;
        rrect(x, 34, w, 18, 9, i == stab ? ACCENT : RGBA(255, 255, 255, 18));
        text(FONT_SMALL, x + 9, 35, i == stab ? WHITE : TEXT2, line);
        x += w + 5;
    }
    button_glyph(x + 1, 43, "R");

    card(LIST_X - 4, LIST_Y - 4, LIST_W + 8, LIST_ROWS * ROW_H + 8);
    if (sview_count == 0) {
        text_center(FONT_BODY, LIST_X + LIST_W / 2, LIST_Y + 60, TEXT2,
                    stab == SV_LOCAL ? "No saves on this PSP." :
                    stab == SV_BACKUP ? "No backups yet." : "No saves in the library.");
        text_center(FONT_SMALL, LIST_X + LIST_W / 2, LIST_Y + 84, DIM,
                    stab == SV_LOCAL ? "" : stab == SV_BACKUP ? "Back them up in \"On this PSP\"." :
                    "Upload ZIPs on the server's web page.");
    } else {
        ease(&br->hl, (float)(br->sel - br->top));
        clip(LIST_X - 4, LIST_Y, LIST_W + 8, LIST_ROWS * ROW_H);
        int hy = LIST_Y + (int)(br->hl * ROW_H);
        rrect(LIST_X, hy, LIST_W - 6, ROW_H, 6, alpha(ACCENT, 140));
        rrect(LIST_X, hy + 4, 3, ROW_H - 8, 1, CYAN);
        for (int i = 0; i < LIST_ROWS && br->top + i < sview_count; i++) {
            int vi = br->top + i;
            Save *s = &saves[sview[vi]];
            int y = LIST_Y + i * ROW_H;
            int ok = s->kind == SV_LOCAL ? s->backed_up : s->on_psp;
            if (s->marked)
                rrect(LIST_X + 8, y + 6, 10, 10, 3, YELLOW);
            else if (ok)
                shape(SHAPE_CIRCLE, LIST_X + 8, y + 6, 10, GREEN);
            snprintf(line, sizeof line, "%s%s%s", s->title[0] ? s->title : s->dir,
                     s->stitle[0] ? " - " : "", s->stitle);
            u32 c = vi == br->sel ? WHITE : s->marked ? YELLOW : RGBA(225, 232, 245, 255);
            text_fit(FONT_BODY, LIST_X + 24, y + 1, LIST_W - 100, c, line);
            if (s->kind == SV_BACKUP && s->versions > 1)
                snprintf(sz, sizeof sz, "%d versions", s->versions);
            else
                human_size(sz, sizeof sz, s->size);
            text_right(FONT_SMALL, LIST_X + LIST_W - 14, y + 4, vi == br->sel ? WHITE : DIM, sz);
        }
        no_clip();
        if (sview_count > LIST_ROWS) {
            int track = LIST_ROWS * ROW_H, th = track * LIST_ROWS / sview_count;
            if (th < 12) th = 12;
            int ty = LIST_Y + (track - th) * br->top / (sview_count - LIST_ROWS);
            rrect(LIST_X + LIST_W - 3, LIST_Y, 3, track, 1, RGBA(255, 255, 255, 20));
            rrect(LIST_X + LIST_W - 3, ty, 3, th, 1, TEXT2);
        }
    }
    if (br->load_failed)
        text(FONT_SMALL, LIST_X, 235, RED, "Server list failed - /\\ reloads");
    else if (stab == SV_LOCAL)
        textf(FONT_SMALL, LIST_X, 235, DIM, "%d saves   -   %d marked   -   green = backed up", sview_count, marked);
    else
        textf(FONT_SMALL, LIST_X, 235, DIM, "%d saves   -   green = also on this PSP", sview_count);

    int px = PANEL_X, pw = SCR_W - PANEL_X - 8;
    card(px, 34, pw, 214);
    if (sview_count) {
        Save *s = &saves[sview[br->sel]];
        Save *icon_src = s->kind == SV_LOCAL ? find_save(SV_BACKUP, s->dir) : s;
        draw_icon(icon_src ? icon_find(icon_src->path) : NULL, s->title[0] ? s->title : s->dir,
                  px + (pw - ICON_W) / 2, 44);
        int y = text_wrap(FONT_BOLD, px + 10, 130, pw - 20, 2, WHITE, s->title[0] ? s->title : s->dir);
        if (s->stitle[0])
            y = text_wrap(FONT_SMALL, px + 10, y + 1, pw - 20, 1, CYAN, s->stitle);
        if (s->detail[0])
            y = text_wrap(FONT_SMALL, px + 10, y + 1, pw - 20, 2, TEXT2, s->detail);
        if (s->kind == SV_LIBRARY && s->note[0])
            y = text_wrap(FONT_SMALL, px + 10, y + 1, pw - 20, 1, YELLOW, s->note);
        if (s->kind == SV_BACKUP) {
            stamp_text(s->stamp, when, sizeof when);
            snprintf(line, sizeof line, "newest %s", when);
        } else {
            snprintf(line, sizeof line, "%s", s->dir);
        }
        text_fit(FONT_SMALL, px + 10, y + 2, pw - 20, DIM, line);
        const char *st;
        u32 sc;
        if (s->kind == SV_LOCAL) {
            st = s->backed_up ? "Backed up" : "No backup yet";
            sc = s->backed_up ? GREEN : YELLOW;
        } else {
            st = s->on_psp ? "Also on this PSP" : "Not on this PSP";
            sc = s->on_psp ? GREEN : TEXT2;
        }
        int sw = text_w(FONT_SMALL, st) + 16;
        rrect(px + 10, 226, sw, 16, 8, alpha(sc, 50));
        text(FONT_SMALL, px + 18, 226, sc, st);
    }
    hint_bar(stab == SV_LOCAL ? "X:Back up|[]:Mark|/\\:Back up all|SELECT:Reload|O:Back" :
             stab == SV_BACKUP ? "X:Restore|SELECT:Reload|O:Back" : "X:Copy to PSP|SELECT:Reload|O:Back");
}

static void saves_screen(void)
{
    static SaveBrowser br;
    const u32 keys_used = REPEAT_MASK | PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_CROSS |
                          PSP_CTRL_SQUARE | PSP_CTRL_TRIANGLE | PSP_CTRL_CIRCLE | PSP_CTRL_SELECT;
    memset(&br, 0, sizeof br);
    push_layer(draw_saves, &br, 1);
    present();
    br.load_failed = load_saves() < 0;

    int last_sel = -1;
    u64 sel_since = 0;
    for (;;) {
        if (br.sel >= sview_count)
            br.sel = sview_count ? sview_count - 1 : 0;
        if (br.sel < br.top)
            br.top = br.sel;
        if (br.sel >= br.top + LIST_ROWS)
            br.top = br.sel - LIST_ROWS + 1;
        if (br.sel != last_sel) {
            last_sel = br.sel;
            sel_since = now_us();
        }
        present();
        u32 b = pressed() & keys_used;
        if (!b) {
            if (!(old_buttons & keys_used) && sview_count && now_us() - sel_since > 200 * 1000) {
                Save *s = &saves[sview[br.sel]];
                Save *src = s->kind == SV_LOCAL ? find_save(SV_BACKUP, s->dir) : s;
                if (src && !icon_find(src->path))
                    icon_fetch_url(src->path, "/psp/saves/icon/");
            }
            continue;
        }
        if (b & PSP_CTRL_CIRCLE)
            break;
        if (b & PSP_CTRL_SELECT) {
            br.load_failed = load_saves() < 0;
            continue;
        }
        if (b & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)) {
            stab = (stab + (b & PSP_CTRL_RTRIGGER ? 1 : 2)) % 3;
            build_save_view();
            br.sel = br.top = 0;
            br.hl = 0;
            continue;
        }
        if ((b & PSP_CTRL_TRIANGLE) && stab == SV_LOCAL && sview_count) {
            char l1[64];
            snprintf(l1, sizeof l1, "All %d saves on this PSP.", sview_count);
            if (message(ACCENT, "Back up all saves?", l1, "Only changed ones are stored again.",
                        "X:Back up|O:Cancel", PSP_CTRL_CROSS | PSP_CTRL_CIRCLE) & PSP_CTRL_CROSS) {
                backup_saves(sview, sview_count);
                br.load_failed = load_saves() < 0;
            }
            continue;
        }
        if (!sview_count)
            continue;
        int sel = br.sel;
        if (b & PSP_CTRL_UP) sel = sel > 0 ? sel - 1 : sview_count - 1;
        if (b & PSP_CTRL_DOWN) sel = sel < sview_count - 1 ? sel + 1 : 0;
        if (b & PSP_CTRL_LEFT) sel = sel > LIST_ROWS ? sel - LIST_ROWS : 0;
        if (b & PSP_CTRL_RIGHT) sel = sel + LIST_ROWS < sview_count ? sel + LIST_ROWS : sview_count - 1;
        if ((b & PSP_CTRL_SQUARE) && stab == SV_LOCAL) {
            saves[sview[sel]].marked ^= 1;
            if (sel < sview_count - 1)
                sel++;
        }
        br.sel = sel;
        if (b & PSP_CTRL_CROSS) {
            Save *s = &saves[sview[br.sel]];
            if (stab == SV_LOCAL) {
                int idx[256], n = 0;
                for (int i = 0; i < sview_count && n < 256; i++)
                    if (saves[sview[i]].marked)
                        idx[n++] = sview[i];
                if (!n)
                    idx[n++] = sview[br.sel];
                backup_saves(idx, n);
            } else {
                char path[160];
                char dir[48];
                snprintf(dir, sizeof dir, "%s", s->dir);
                if (choose_version(s, path, sizeof path) < 0)
                    continue;
                int r = restore_save(s, path);
                if (r == DL_OK) {
                    char l1[120];
                    snprintf(l1, sizeof l1, "PSP/SAVEDATA/%s", dir);
                    message(GREEN, "Save copied to the PSP", l1, "Start the game and load it.",
                            "X:OK", PSP_CTRL_CROSS);
                }
            }
            br.load_failed = load_saves() < 0;
        }
    }
    save_icons_forget();
    pop_layer();
}

/* --------------------------------------------------------------- UMD dump */
/*
 * umd0: is the whole disc as one file - exactly the bytes an .iso holds, so
 * dumping is reading it from end to end. disc0: is the same disc as a file
 * system; the title and the disc ID come from its PARAM.SFO.
 *
 * The disc goes to the server in pieces of UMD_SPAN bytes, each one a POST
 * whose body is streamed straight from the drive, so nothing bigger than
 * UMD_READ is ever held in memory. The server keeps whole pieces only and
 * says how many bytes it has, so a dump that breaks continues where it
 * stopped - even days later.
 */

#define UMD_SECTOR 2048              /* umd0: seeks in sectors, not bytes */
#define UMD_SPAN (2 * 1024 * 1024)   /* bytes per request: a drop loses little */
#define UMD_READ (256 * 1024)        /* bytes per read from the drive */

enum { DUMP_SERVER, DUMP_STICK, DUMP_BOTH };

typedef struct {
    char title[80], disc_id[16], name[112];
    long long size;                  /* bytes on the disc */
    long long done;                  /* bytes dumped */
    long long session;               /* bytes this session, for the speed */
    u64 start;
    int target;
    char note[96];
    u32 note_color;
} Dump;

static void draw_dump(void *ctx)
{
    Dump *d = ctx;
    char a[32], b[32], line[160];
    double secs = (now_us() - d->start) / 1000000.0;
    double speed = secs > 1.0 ? d->session / secs : 0;
    double pct = d->size ? 100.0 * d->done / d->size : 0;

    top_bar("Dumping UMD");
    card(10, 36, SCR_W - 20, 208);
    int y = text_wrap(FONT_BOLD, 24, 48, SCR_W - 48, 2, WHITE, d->title[0] ? d->title : "UMD disc");
    snprintf(line, sizeof line, "%s%s%s", d->disc_id,
             region(d->disc_id)[0] ? "  -  " : "", region(d->disc_id));
    text_fit(FONT_SMALL, 24, y + 2, SCR_W - 48, TEXT2, line);
    text_fit(FONT_SMALL, 24, y + 20, SCR_W - 48, DIM,
             d->target == DUMP_SERVER ? "to the server" :
             d->target == DUMP_STICK ? "to the Memory Stick" :
                                       "to the server and the Memory Stick");

    textf(FONT_TITLE, 24, 140, WHITE, "%.1f%%", pct);
    human_size(a, sizeof a, d->done);
    human_size(b, sizeof b, d->size);
    snprintf(line, sizeof line, "%s of %s", a, b);
    text_right(FONT_BODY, SCR_W - 24, 145, TEXT2, line);
    progress_bar(24, 170, SCR_W - 48, 10, pct, ACCENT, CYAN);

    if (speed > 0) {
        int eta = d->size > d->done ? (int)((d->size - d->done) / speed) : 0;
        int sx = textf(FONT_BOLD, 24, 192, WHITE, "%.0f KB/s", speed / 1024);
        textf(FONT_BODY, sx + 12, 192, TEXT2, "%d:%02d:%02d left", eta / 3600, eta / 60 % 60, eta % 60);
    } else {
        text(FONT_BODY, 24, 192, TEXT2, "measuring speed...");
    }
    if (d->note[0])
        text_fit(FONT_SMALL, 24, 214, SCR_W - 48, d->note_color, d->note);
    hint_bar("O:Cancel (the dump continues next time)");
}

/* Keep only what both a FAT card and the server accept in a name. */
static void safe_filename(const char *in, char *out, size_t n)
{
    size_t o = 0;
    for (; *in && o + 1 < n; in++) {
        unsigned char c = *in;
        if (isalnum(c) || c == ' ' || c == '-' || c == '_' || c == '(' || c == ')')
            out[o++] = c;
        else if (o && out[o - 1] != ' ')
            out[o++] = ' ';
    }
    while (o && (out[o - 1] == ' ' || out[o - 1] == '.'))
        o--;
    out[o] = 0;
}

/* Title and disc ID of the disc in the drive. */
static void disc_info(Dump *d)
{
    static unsigned char buf[8192];
    int n = read_sfo_file("disc0:/PSP_GAME/PARAM.SFO", buf, sizeof buf);
    if (n > 0) {
        sfo_string(buf, n, "TITLE", d->title, sizeof d->title);
        sfo_string(buf, n, "DISC_ID", d->disc_id, sizeof d->disc_id);
    }
    if (!d->disc_id[0]) {                    /* UMD_DATA.BIN starts with the ID */
        SceUID fd = sceIoOpen("disc0:/UMD_DATA.BIN", PSP_O_RDONLY, 0);
        if (fd >= 0) {
            char raw[24] = "";
            int got = sceIoRead(fd, raw, sizeof raw - 1);
            sceIoClose(fd);
            if (got > 0) {
                raw[got] = 0;
                char *bar = strchr(raw, '|');
                if (bar)
                    *bar = 0;
                snprintf(d->disc_id, sizeof d->disc_id, "%s", raw);
            }
        }
    }
    char *o = d->disc_id;                    /* the server only takes these */
    for (char *p = d->disc_id; *p; p++)
        if (isalnum((unsigned char)*p) || *p == '_' || *p == '-')
            *o++ = *p;
    *o = 0;
    if (!d->disc_id[0])
        snprintf(d->disc_id, sizeof d->disc_id, "UMD");
}

/* Start the drive and open the disc as one file. Returns the fd, or <0 with
 * a reason in err. */
static SceUID umd_open(long long *size, char *err, size_t errn)
{
    if (sceUmdCheckMedium() == 0) {
        snprintf(err, errn, "There is no disc in the drive.");
        return -1;
    }
    int r = sceUmdActivate(1, "disc0:");      /* a disc already in use is fine */
    if (r < 0)
        lg("umd: sceUmdActivate returned 0x%08X", r);
    sceUmdWaitDriveStat(PSP_UMD_READY);
    SceUID fd = sceIoOpen("umd0:", PSP_O_RDONLY, 0);
    if (fd < 0) {
        snprintf(err, errn, "The drive did not open the disc (0x%08X).", fd);
        lg("umd: sceIoOpen(umd0:) failed 0x%08X", fd);
        return -1;
    }
    /* umd0: counts in 2048-byte sectors: the end position is the sector count */
    *size = (long long)sceIoLseek(fd, 0, PSP_SEEK_END) * UMD_SECTOR;
    sceIoLseek(fd, 0, PSP_SEEK_SET);
    if (*size <= 0) {
        snprintf(err, errn, "The drive did not say how big the disc is.");
        lg("umd: bad disc size %lld", *size);
        sceIoClose(fd);
        return -1;
    }
    return fd;
}

/* Read `want` bytes (whole sectors) at byte position `pos` from umd0:. The
 * raw drive counts in sectors, so ask that way first; if it refuses, try a
 * byte count. What worked is remembered (and logged once). Returns want or a
 * negative error. */
static int umd_units = 0;                /* 0 unknown, 1 sectors, 2 bytes */

static int umd_read(SceUID umd, void *buf, int want, long long pos)
{
    for (int units = umd_units ? umd_units : 1; units <= (umd_units ? umd_units : 2); units++) {
        if (sceIoLseek(umd, pos / UMD_SECTOR, PSP_SEEK_SET) != pos / UMD_SECTOR)
            return -2;
        int got = sceIoRead(umd, buf, units == 1 ? want / UMD_SECTOR : want);
        if (!umd_units)
            lg("umd: first read of %d bytes asked in %s -> 0x%08X", want,
               units == 1 ? "sectors" : "bytes", got);
        if (got == (units == 1 ? want / UMD_SECTOR : want) || got == want) {
            umd_units = units;
            return want;
        }
        if (umd_units)
            return got < 0 ? got : -1;
    }
    return -1;
}

/* Tell the server which disc is coming; sets the token and the bytes it has. */
static int umd_begin(Dump *d, char *token, size_t tn, long long *got, char *err, size_t errn)
{
    char url[512], enc[240];
    int status;
    url_encode(d->title, enc, sizeof enc);
    snprintf(url, sizeof url, "/psp/umd/begin/%s?size=%lld&title=%s", d->disc_id, d->size, enc);
    char *r = http_text("POST", url, "", 0, &status);
    char *tab = r ? strchr(r, '\t') : NULL;
    if (!r || status != 200) {
        snprintf(err, errn, "The server refused the dump (HTTP %d).", status);
        free(r);
        return -1;
    }
    if (!tab) {
        snprintf(err, errn, "The server sent an answer I do not understand.");
        free(r);
        return -1;
    }
    *tab = 0;
    trim(r);
    snprintf(token, tn, "%s", r);
    *got = atoll(tab + 1);
    free(r);
    return 0;
}

/* Dump the disc. 1 = done, 0 = cancelled, -1 = error (reason in err). */
static int dump_disc(Dump *d, SceUID umd, char *err, size_t errn)
{
    char url[512], part[320] = "", iso[320] = "", dir[300] = "", token[48] = "";
    unsigned char *buf = memalign(64, UMD_READ);   /* the drive wants aligned buffers */
    SceUID iso_fd = -1;
    int to_server = d->target != DUMP_STICK, to_stick = d->target != DUMP_SERVER;
    long long server_got = 0, stick_done = 0, off = 0;
    int result = -1, tries = 0;

    if (!buf) {
        snprintf(err, errn, "Out of memory.");
        return -1;
    }
    if (to_server && umd_begin(d, token, sizeof token, &server_got, err, errn) < 0)
        goto out;
    if (to_stick) {
        snprintf(dir, sizeof dir, "%s/ISO", cfg_root);
        mkdirs(dir);
        snprintf(iso, sizeof iso, "%s/%s.iso", dir, d->name);
        snprintf(part, sizeof part, "%s.part", iso);
        long long have = file_size(part);
        stick_done = have > 0 ? have - have % UMD_READ : 0;   /* whole reads only */
        iso_fd = sceIoOpen(part, PSP_O_WRONLY | PSP_O_CREAT, 0777);
        if (iso_fd < 0) {
            snprintf(err, errn, "Cannot write to %s.", dir);
            goto out;
        }
    }
    off = to_server && to_stick ? (server_got < stick_done ? server_got : stick_done)
                                : to_server ? server_got : stick_done;
    off -= off % UMD_SECTOR;                 /* the drive seeks by whole sectors */
    d->done = off;
    lg("umd: dumping %s [%s] %lld bytes from %lld, target %d",
       d->title, d->disc_id, d->size, off, d->target);

    while (off < d->size) {
        Http h;
        int broke = 0, cancel = 0;
        long long span = d->size - off;
        if (span > UMD_SPAN)
            span = UMD_SPAN;
        if (to_server) {
            snprintf(url, sizeof url, "/psp/umd/put/%s?offset=%lld", token, off);
            if (http_open(&h, "POST", url, 0, -1, NULL, (int)span) < 0)
                goto retry;
        }
        if (sceIoLseek(umd, off / UMD_SECTOR, PSP_SEEK_SET) != off / UMD_SECTOR ||
            (to_stick && sceIoLseek(iso_fd, off, PSP_SEEK_SET) != off)) {
            snprintf(err, errn, "Lost the place in the file at %lld bytes.", off);
            if (to_server)
                http_close(&h);
            goto out;
        }
        for (long long sent = 0; sent < span; ) {
            int want = (int)(span - sent > UMD_READ ? UMD_READ : span - sent);
            int got = umd_read(umd, buf, want, off + sent);
            if (got != want) {                /* a scratched disc or a tired drive */
                snprintf(err, errn, "Cannot read the disc at %lld bytes (0x%08X).", off + sent, got);
                lg("umd: read at %lld wanted %d, got %d", off + sent, want, got);
                if (to_server)
                    http_close(&h);
                goto out;
            }
            if (to_stick) {
                if (sceIoWrite(iso_fd, buf, got) != got) {
                    snprintf(err, errn, "Cannot write to the Memory Stick (is it full?).");
                    if (to_server)
                        http_close(&h);
                    goto out;
                }
                if (off + sent + got > stick_done)
                    stick_done = off + sent + got;
            }
            if (to_server) {
                for (int s = 0; s < got; ) {
                    int w = net_send(&h, (char *)buf + s, got - s);
                    if (w <= 0) {
                        broke = 1;
                        break;
                    }
                    s += w;
                    d->done = off + sent + s;
                    d->session += w;
                    scePowerTick(PSP_POWER_TICK_ALL);   /* no auto sleep */
                    present();
                    cancel = cancel || cancel_pressed();
                }
            } else {
                d->session += got;
                scePowerTick(PSP_POWER_TICK_ALL);
                present();
                cancel = cancel || cancel_pressed();
            }
            if (broke)
                break;
            sent += got;
            d->done = off + sent;
            if (cancel) {
                if (to_server)
                    http_close(&h);
                result = 0;
                goto out;
            }
        }
        if (to_server) {
            int status = broke ? 0 : (http_headers(&h) == 0 ? h.status : 0);
            http_close(&h);
            if (status != 200) {
                lg("umd: the piece at %lld did not arrive (HTTP %d)", off, status);
                goto retry;
            }
            tries = 0;
        }
        off += span;
        d->done = off;
        d->note[0] = 0;
        continue;
retry:
        /* The server keeps whole pieces only, so ask it where it really is. */
        if (++tries > RETRIES) {
            snprintf(err, errn, "The server stopped answering at %lld bytes.", off);
            goto out;
        }
        snprintf(d->note, sizeof d->note, "Connection lost, trying again (%d of %d)...", tries, RETRIES);
        d->note_color = YELLOW;
        present();
        sceKernelDelayThread(2 * 1000 * 1000);
        if (cancel_pressed()) {
            result = 0;
            goto out;
        }
        if (umd_begin(d, token, sizeof token, &server_got, err, errn) < 0)
            goto out;
        /* Never jump past what the card holds, or the ISO on it gets a hole:
         * the server can be ahead after an earlier server-only dump. */
        off = to_stick && stick_done < server_got ? stick_done : server_got;
        d->done = off;
    }

    if (to_server) {
        int status;
        snprintf(url, sizeof url, "/psp/umd/commit/%s", token);
        char *r = http_text("POST", url, "", 0, &status);
        char *tab = r ? strchr(r, '\t') : NULL;
        if (status != 200) {
            snprintf(err, errn, "The server did not take the finished dump (HTTP %d).", status);
            free(r);
            goto out;
        }
        if (tab) {                            /* the name it was stored as */
            trim(tab + 1);
            snprintf(d->name, sizeof d->name, "%s", tab + 1);
        }
        free(r);
    }
    if (to_stick) {
        sceIoClose(iso_fd);
        iso_fd = -1;
        sceIoRemove(iso);                     /* an older dump of the same disc */
        if (sceIoRename(part, iso) < 0)
            lg("umd: cannot rename %s", part);
    }
    lg("umd: %s finished, %lld bytes", d->name, d->size);
    result = 1;
out:
    free(buf);
    if (iso_fd >= 0)
        sceIoClose(iso_fd);
    if (result < 0)
        lg("umd: dump failed: %s", err);
    return result;
}

/* Menu entry: look at the disc, ask where it should go, dump it. */
static void umd_screen(void)
{
    Dump d;
    char err[160] = "", items[3][48], clean[96], a[32], b[32], line[160], url[320];
    BusyBox box = { "Reading the disc", "Starting the drive...", 0, 0 };
    SceUID umd;
    memset(&d, 0, sizeof d);

    push_layer(draw_busy, &box, 0);
    present();
    umd = umd_open(&d.size, err, sizeof err);
    if (umd >= 0) {
        box.what = "Reading the title...";
        present();
        disc_info(&d);
    }
    pop_layer();
    if (umd < 0) {
        message(RED, "Nothing to dump", err, "Put a UMD in and try again.", "X:OK", PSP_CTRL_CROSS);
        return;
    }
    safe_filename(d.title, clean, sizeof clean);
    snprintf(d.name, sizeof d.name, "%s%s%s", clean, clean[0] ? "_" : "", d.disc_id);
    human_size(a, sizeof a, d.size);
    lg("umd: disc %s [%s], %s", d.title, d.disc_id, a);

    /* what the server has of this disc already */
    int status, dumped = 0;
    long long uploaded = 0;
    snprintf(url, sizeof url, "/psp/umd/status/%s?size=%lld", d.disc_id, d.size);
    char *st = http_text("GET", url, NULL, 0, &status);
    if (st && status == 200) {
        char *tab = strchr(st, '\t');
        uploaded = atoll(st);
        dumped = tab ? atoi(tab + 1) : 0;
    }
    free(st);
    if (dumped) {
        snprintf(line, sizeof line, "The server already has %d dump%s of %s.",
                 dumped, dumped > 1 ? "s" : "", d.disc_id);
        message(YELLOW, "This disc is already dumped", line,
                "Dumping it again makes another file.", "X:OK", PSP_CTRL_CROSS);
    } else if (uploaded > 0) {
        human_size(b, sizeof b, uploaded);
        snprintf(line, sizeof line, "%s of %s is already on the server.", b, a);
        message(CYAN, "Unfinished dump found", line,
                "It carries on where it stopped.", "X:OK", PSP_CTRL_CROSS);
    }

    snprintf(items[0], sizeof items[0], "To the server");
    snprintf(items[1], sizeof items[1], "To the Memory Stick (ISO/)");
    snprintf(items[2], sizeof items[2], "To both");
    int sel = menu(d.title[0] ? d.title : "Dump this disc", items, 3, 0);
    if (sel < 0) {
        sceIoClose(umd);
        return;
    }
    d.target = sel;

    if (d.target != DUMP_SERVER) {            /* is there room on the card? */
        char path[320];
        snprintf(path, sizeof path, "%s/ISO/%s.iso.part", cfg_root, d.name);
        long long have = file_size(path), freeb = free_space();
        long long need = d.size - (have > 0 ? have : 0);
        if (freeb >= 0 && freeb < need) {
            human_size(a, sizeof a, need);
            human_size(b, sizeof b, freeb);
            snprintf(line, sizeof line, "%s needed, %s free.", a, b);
            message(RED, "Not enough room on the card", line,
                    "Dump to the server instead.", "X:OK", PSP_CTRL_CROSS);
            sceIoClose(umd);
            return;
        }
    }
    human_size(a, sizeof a, d.size);          /* the space check reused a */
    snprintf(line, sizeof line, "%s from the disc %s", a, d.disc_id);
    if (message(ACCENT, "Start the dump?", line,
                "It takes a while - keep the PSP on the charger.",
                "X:Start|O:Back", PSP_CTRL_CROSS | PSP_CTRL_CIRCLE) != PSP_CTRL_CROSS) {
        sceIoClose(umd);
        return;
    }

    d.start = now_us();
    push_layer(draw_dump, &d, 1);
    int r = dump_disc(&d, umd, err, sizeof err);
    pop_layer();
    sceIoClose(umd);
    send_log();
    if (r > 0)
        message(GREEN, "Dump finished", d.name,
                d.target == DUMP_STICK ? "It is on the card in ISO/." : "It is on the server.",
                "X:OK", PSP_CTRL_CROSS);
    else if (r == 0)
        message(YELLOW, "Dump stopped", "What is already dumped is kept.",
                "Start it again to carry on.", "X:OK", PSP_CTRL_CROSS);
    else
        message(RED, "Dump failed", err, "The log has the details.", "X:OK", PSP_CTRL_CROSS);
}

/* ------------------------------------------- UMD dumps kept on the server */
/*
 * The dumps made above, listed back so they can be copied onto this PSP. They
 * land in <root>/ISO, where the custom firmware's ISO loader looks for them,
 * and they come down through the same resumable downloader as the games.
 */

typedef struct {
    char name[112];                  /* file name on the server */
    char title[80];
    long long size;
    int here;                        /* already in <root>/ISO, whole */
} Iso;

static Iso *isos;
static int iso_count, iso_cap;

typedef struct {
    int sel, top;
    float hl;                        /* animated highlight row */
    int load_failed;
    long long freeb;                 /* free space, read when the list is read */
} IsoBrowser;

static void iso_dir(char *out, size_t n)
{
    snprintf(out, n, "%s/ISO", cfg_root);
}

/* Read the list of dumps from the server. 0 = ok, -1 = failed. */
static int load_isos(void)
{
    char dir[300], path[440];
    int status, result = 0;
    iso_count = 0;
    iso_dir(dir, sizeof dir);
    char *list = http_text("GET", "/psp/umd/list", NULL, 0, &status);
    if (!list || status != 200) {
        lg("umd: dump list failed, HTTP %d", status);
        result = -1;
    } else {
        char *save_ptr;
        for (char *line = strtok_r(list, "\n", &save_ptr); line;
             line = strtok_r(NULL, "\n", &save_ptr)) {
            char *f[3];
            int nf = split_tabs(line, f, 3);
            if (nf < 2 || !f[0][0])
                continue;
            if (iso_count == iso_cap) {
                int cap = iso_cap ? iso_cap * 2 : 32;
                Iso *n = realloc(isos, cap * sizeof *n);
                if (!n)
                    break;
                isos = n;
                iso_cap = cap;
            }
            Iso *it = &isos[iso_count++];
            memset(it, 0, sizeof *it);
            snprintf(it->name, sizeof it->name, "%s", f[0]);
            it->size = atoll(f[1]);
            if (nf >= 3)
                snprintf(it->title, sizeof it->title, "%s", f[2]);
            snprintf(path, sizeof path, "%s/%s", dir, it->name);
            it->here = file_size(path) == it->size;
        }
        lg("umd: %d dumps on the server", iso_count);
    }
    free(list);
    return result;
}

static void draw_isos(void *ctx)
{
    IsoBrowser *br = ctx;
    char line[200], sz[32];

    top_bar("UMD dumps on the server");
    card(LIST_X - 4, LIST_Y - 4, LIST_W + 8, LIST_ROWS * ROW_H + 8);
    if (!iso_count) {
        text_center(FONT_BODY, LIST_X + LIST_W / 2, LIST_Y + 60, TEXT2, "No dumps on the server.");
        text_center(FONT_SMALL, LIST_X + LIST_W / 2, LIST_Y + 84, DIM,
                    "Dump a UMD first (START menu).");
    } else {
        ease(&br->hl, (float)(br->sel - br->top));
        clip(LIST_X - 4, LIST_Y, LIST_W + 8, LIST_ROWS * ROW_H);
        int hy = LIST_Y + (int)(br->hl * ROW_H);
        rrect(LIST_X, hy, LIST_W - 6, ROW_H, 6, alpha(ACCENT, 140));
        rrect(LIST_X, hy + 4, 3, ROW_H - 8, 1, CYAN);
        for (int i = 0; i < LIST_ROWS && br->top + i < iso_count; i++) {
            int vi = br->top + i, y = LIST_Y + i * ROW_H;
            Iso *it = &isos[vi];
            if (it->here)
                shape(SHAPE_CIRCLE, LIST_X + 8, y + 6, 10, GREEN);
            text_fit(FONT_BODY, LIST_X + 24, y + 1, LIST_W - 100,
                     vi == br->sel ? WHITE : RGBA(225, 232, 245, 255),
                     it->title[0] ? it->title : it->name);
            human_size(sz, sizeof sz, it->size);
            text_right(FONT_SMALL, LIST_X + LIST_W - 14, y + 4, vi == br->sel ? WHITE : DIM, sz);
        }
        no_clip();
        if (iso_count > LIST_ROWS) {
            int track = LIST_ROWS * ROW_H, th = track * LIST_ROWS / iso_count;
            if (th < 12)
                th = 12;
            int ty = LIST_Y + (track - th) * br->top / (iso_count - LIST_ROWS);
            rrect(LIST_X + LIST_W - 3, LIST_Y, 3, track, 1, RGBA(255, 255, 255, 20));
            rrect(LIST_X + LIST_W - 3, ty, 3, th, 1, TEXT2);
        }
    }
    if (br->load_failed)
        text(FONT_SMALL, LIST_X, 235, RED, "Server list failed - SELECT reloads");
    else
        textf(FONT_SMALL, LIST_X, 235, DIM, "%d dump%s   -   green = already on this PSP",
              iso_count, iso_count == 1 ? "" : "s");

    int px = PANEL_X, pw = SCR_W - PANEL_X - 8;
    card(px, 34, pw, 214);
    if (iso_count) {
        Iso *it = &isos[br->sel];
        int y = text_wrap(FONT_BOLD, px + 10, 44, pw - 20, 3, WHITE,
                          it->title[0] ? it->title : it->name);
        y = text_wrap(FONT_SMALL, px + 10, y + 2, pw - 20, 2, TEXT2, it->name);
        human_size(sz, sizeof sz, it->size);
        snprintf(line, sizeof line, "%s   -   %s", sz,
                 strstr(it->name, ".cso") ? "CSO (packed)" : "ISO");
        text_fit(FONT_SMALL, px + 10, y + 6, pw - 20, CYAN, line);
        if (br->freeb >= 0) {
            human_size(sz, sizeof sz, br->freeb);
            snprintf(line, sizeof line, "%s free on the card", sz);
            text_fit(FONT_SMALL, px + 10, y + 24, pw - 20, DIM, line);
        }
        const char *st = it->here ? "Already on this PSP" : "Not on this PSP";
        u32 sc = it->here ? GREEN : TEXT2;
        int sw = text_w(FONT_SMALL, st) + 16;
        rrect(px + 10, 226, sw, 16, 8, alpha(sc, 50));
        text(FONT_SMALL, px + 18, 226, sc, st);
    }
    hint_bar("X:Copy to PSP|SELECT:Reload|O:Back");
}

/* Copy one dump into <root>/ISO, resuming an unfinished one. */
static int download_iso(Iso *it)
{
    char base[300];
    Progress p;
    iso_dir(base, sizeof base);
    mkdirs(base);
    memset(&p, 0, sizeof p);
    p.base = base;
    p.folder = "";                   /* the dump is one file, not a game folder */
    p.local = "";
    p.title = it->title[0] ? it->title : it->name;
    p.url_prefix = "/psp/umd/file/";
    p.index = p.count = 1;
    p.file_index = p.file_count = 1;
    p.total = it->size;
    p.start = now_us();
    push_layer(draw_progress_screen, &p, 1);
    int r = download_file(&p, it->name, it->size);
    pop_layer();
    send_log();
    return r;
}

static void iso_screen(void)
{
    static IsoBrowser br;
    const u32 keys_used = REPEAT_MASK | PSP_CTRL_CROSS | PSP_CTRL_CIRCLE | PSP_CTRL_SELECT;
    memset(&br, 0, sizeof br);
    push_layer(draw_isos, &br, 1);
    present();
    br.load_failed = load_isos() < 0;
    br.freeb = free_space();

    for (;;) {
        if (br.sel >= iso_count)
            br.sel = iso_count ? iso_count - 1 : 0;
        if (br.sel < br.top)
            br.top = br.sel;
        if (br.sel >= br.top + LIST_ROWS)
            br.top = br.sel - LIST_ROWS + 1;
        present();
        u32 b = pressed() & keys_used;
        if (!b)
            continue;
        if (b & PSP_CTRL_CIRCLE)
            break;
        if (b & PSP_CTRL_SELECT) {
            br.load_failed = load_isos() < 0;
            br.freeb = free_space();
            continue;
        }
        if (!iso_count)
            continue;
        int sel = br.sel;
        if (b & PSP_CTRL_UP) sel = sel > 0 ? sel - 1 : iso_count - 1;
        if (b & PSP_CTRL_DOWN) sel = sel < iso_count - 1 ? sel + 1 : 0;
        if (b & PSP_CTRL_LEFT) sel = sel > LIST_ROWS ? sel - LIST_ROWS : 0;
        if (b & PSP_CTRL_RIGHT) sel = sel + LIST_ROWS < iso_count ? sel + LIST_ROWS : iso_count - 1;
        br.sel = sel;
        if (b & PSP_CTRL_CROSS) {
            Iso *it = &isos[br.sel];
            char need_text[32], free_text[32], l1[160], dir[300], path[440];
            iso_dir(dir, sizeof dir);
            snprintf(path, sizeof path, "%s/%s.part", dir, it->name);
            long long have = file_size(path);
            long long need = it->size - (have > 0 ? have : 0);
            long long freeb = free_space();
            if (it->here) {
                if (!(message(YELLOW, "Already on this PSP", it->name, "Copy it again?",
                              "X:Copy|O:Back", PSP_CTRL_CROSS | PSP_CTRL_CIRCLE) & PSP_CTRL_CROSS))
                    continue;
            } else if (freeb >= 0 && freeb < need) {
                human_size(need_text, sizeof need_text, need);
                human_size(free_text, sizeof free_text, freeb);
                snprintf(l1, sizeof l1, "%s needed, %s free.", need_text, free_text);
                message(RED, "Not enough room on the card", l1,
                        "Make some room and try again.", "X:OK", PSP_CTRL_CROSS);
                continue;
            }
            int r = download_iso(it);
            if (r == DL_OK) {
                snprintf(l1, sizeof l1, "ISO/%s", it->name);
                message(GREEN, "Dump copied to the PSP", l1,
                        "Start it from the firmware's ISO loader.", "X:OK", PSP_CTRL_CROSS);
            } else if (r != DL_CANCEL) {
                message(RED, "Copy failed", "What came down is kept as .part.",
                        "See the log: START menu > View log.", "X:OK", PSP_CTRL_CROSS);
            }
            br.load_failed = load_isos() < 0;
            br.freeb = free_space();
        }
    }
    pop_layer();
}

static int main_menu(void)
{
    char items[13][48];
    int n, sel = 0;
    for (;;) {
        n = 0;
        snprintf(items[n++], sizeof items[0], "Saves (back up / restore / 100%%)");
        snprintf(items[n++], sizeof items[0], "Dump the UMD in the drive");
        snprintf(items[n++], sizeof items[0], "UMD dumps on the server");
        snprintf(items[n++], sizeof items[0], "Search...");
        snprintf(items[n++], sizeof items[0], "Sort by: %s", cfg_sort ? "size (biggest first)" : "name");
        snprintf(items[n++], sizeof items[0], "Download folder: PSP/GAME%s%.20s", cfg_dest[0] ? "/" : "", cfg_dest);
        snprintf(items[n++], sizeof items[0], "Ask for the folder each time: %s", cfg_ask_dest ? "yes" : "no");
        snprintf(items[n++], sizeof items[0], "Unmark all");
        snprintf(items[n++], sizeof items[0], "Reload list from server");
        snprintf(items[n++], sizeof items[0], "Network speed test");
        snprintf(items[n++], sizeof items[0], "View log");
        snprintf(items[n++], sizeof items[0], "Send log to server");
        snprintf(items[n++], sizeof items[0], "Exit");
        sel = menu("Menu", items, n, sel);
        switch (sel) {
        case -1: return ACT_NONE;
        case 0: saves_screen(); return ACT_NONE;
        case 1: umd_screen(); return ACT_NONE;
        case 2: iso_screen(); return ACT_NONE;
        case 3: search(); return ACT_NONE;
        case 4: cfg_sort ^= 1; save_settings(); build_view(); return ACT_NONE;
        case 5: choose_dest(); return ACT_NONE;
        case 6: cfg_ask_dest ^= 1; save_settings(); break;     /* stay in the menu */
        case 7: for (int i = 0; i < game_count; i++) games[i].marked = 0; return ACT_NONE;
        case 8: return ACT_RELOAD;
        case 9: speed_test(); return ACT_NONE;
        case 10: view_log(); return ACT_NONE;
        case 11: send_log_box(); return ACT_NONE;
        case 12: send_log(); quit(); return ACT_NONE;
        }
    }
}

typedef struct {
    int sel, top;
    float hl;                     /* animated highlight row */
} Browser;

static void draw_browser(void *ctx)
{
    Browser *br = ctx;
    char sz[32], fr[32], name[64], id[16], line[96];
    int counts[3] = { game_count, 0, 0 };
    int marked = 0;
    for (int i = 0; i < game_count; i++) {
        counts[is_installed(&games[i]) ? TAB_INSTALLED : TAB_MISSING]++;
        marked += games[i].marked;
    }
    top_bar(game_count < game_total ? "loading..." : "Games");

    /* tabs */
    static const char *names[3] = { "All", "Not installed", "Installed" };
    int x = LIST_X;
    x += button_glyph(x, 43, "L") + 6;
    for (int i = 0; i < 3; i++) {
        snprintf(line, sizeof line, "%s  %d", names[i], counts[i]);
        int w = text_w(FONT_SMALL, line) + 18;
        if (i == tab)
            rrect(x, 34, w, 18, 9, ACCENT);
        else
            rrect(x, 34, w, 18, 9, RGBA(255, 255, 255, 18));
        text(FONT_SMALL, x + 9, 35, i == tab ? WHITE : TEXT2, line);
        x += w + 5;
    }
    button_glyph(x + 1, 43, "R");

    /* list */
    card(LIST_X - 4, LIST_Y - 4, LIST_W + 8, LIST_ROWS * ROW_H + 8);
    if (view_count == 0) {
        text_center(FONT_BODY, LIST_X + LIST_W / 2, LIST_Y + 60, TEXT2,
                    query[0] ? "Nothing matches the search." :
                    tab != TAB_ALL ? "No games in this tab." : "No games on the server yet.");
        if (query[0])
            text_center(FONT_SMALL, LIST_X + LIST_W / 2, LIST_Y + 84, DIM, "SELECT: change it   O: clear it");
    } else {
        ease(&br->hl, (float)(br->sel - br->top));
        clip(LIST_X - 4, LIST_Y, LIST_W + 8, LIST_ROWS * ROW_H);
        int hy = LIST_Y + (int)(br->hl * ROW_H);
        rrect(LIST_X, hy, LIST_W - 6, ROW_H, 6, alpha(ACCENT, 140));
        rrect(LIST_X, hy + 4, 3, ROW_H - 8, 1, CYAN);
        for (int i = 0; i < LIST_ROWS; i++) {
            int vi = br->top + i;
            if (vi >= view_count)
                break;
            Game *g = &games[view[vi]];
            int y = LIST_Y + i * ROW_H, here = is_installed(g);
            split_name(g->folder, name, sizeof name, id);
            human_size(sz, sizeof sz, g->size);
            if (g->marked) {
                rrect(LIST_X + 8, y + 6, 10, 10, 3, YELLOW);
            } else if (here) {
                shape(SHAPE_CIRCLE, LIST_X + 8, y + 6, 10, GREEN);
            }
            u32 c = vi == br->sel ? WHITE : g->marked ? YELLOW : here ? GREEN : RGBA(225, 232, 245, 255);
            text_fit(FONT_BODY, LIST_X + 24, y + 1, LIST_W - 100, c, name);
            text_right(FONT_SMALL, LIST_X + LIST_W - 14, y + 4, vi == br->sel ? WHITE : DIM, sz);
        }
        no_clip();
        if (view_count > LIST_ROWS) {              /* scrollbar */
            int track = LIST_ROWS * ROW_H, th = track * LIST_ROWS / view_count;
            if (th < 12) th = 12;
            int ty = LIST_Y + (track - th) * br->top / (view_count - LIST_ROWS);
            rrect(LIST_X + LIST_W - 3, LIST_Y, 3, track, 1, RGBA(255, 255, 255, 20));
            rrect(LIST_X + LIST_W - 3, ty, 3, th, 1, TEXT2);
        }
    }

    /* info line under the list */
    human_size(fr, sizeof fr, free_bytes);
    if (query[0])
        textf(FONT_SMALL, LIST_X, 235, YELLOW, "Search \"%s\": %d   (O clears it)", query, view_count);
    else if (load_failed && game_count < game_total)
        textf(FONT_SMALL, LIST_X, 235, RED, "Only %d of %d loaded (network error) - /\\ reloads", game_count, game_total);
    else
        textf(FONT_SMALL, LIST_X, 235, DIM, "%d games%s   -   %s free   -   %d marked", game_total,
              game_count < game_total ? " (loading)" : "", free_bytes >= 0 ? fr : "?", marked);

    /* details of the selected game */
    int px = PANEL_X, pw = SCR_W - PANEL_X - 8;
    card(px, 34, pw, 214);
    if (view_count) {
        Game *g = &games[view[br->sel]];
        split_name(g->folder, name, sizeof name, id);
        human_size(sz, sizeof sz, g->size);
        draw_icon(icon_find(g->folder), name, px + (pw - ICON_W) / 2, 44);
        int y = text_wrap(FONT_BOLD, px + 10, 130, pw - 20, 2, WHITE, name);
        snprintf(line, sizeof line, "%s%s%s", id, id[0] && region(id)[0] ? "  -  " : "", region(id));
        text_fit(FONT_SMALL, px + 10, y + 1, pw - 20, TEXT2, line[0] ? line : "no game ID");
        text(FONT_BODY, px + 10, y + 16, WHITE, sz);
        const char *st = is_installed(g) ? "On this PSP" : g->marked ? "Marked" : "Not on this PSP";
        u32 sc = is_installed(g) ? GREEN : g->marked ? YELLOW : TEXT2;
        int sw = text_w(FONT_SMALL, st) + 16;
        rrect(px + 10, y + 38, sw, 16, 8, alpha(sc, 50));
        text(FONT_SMALL, px + 18, y + 38, sc, st);
    }
    snprintf(line, sizeof line, "to PSP/GAME%s%s%s", cfg_dest[0] ? "/" : "", cfg_dest, cfg_ask_dest ? " (asks)" : "");
    text_fit(FONT_SMALL, px + 10, 228, pw - 20, DIM, line);

    hint_bar("X:Get|[]:Mark|SELECT:Search|START:Menu|/\\:Reload");
}

static void browser(int refresh)
{
    static Browser br;
    const u32 keys_used = REPEAT_MASK | PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_CROSS |
                          PSP_CTRL_SQUARE | PSP_CTRL_TRIANGLE | PSP_CTRL_CIRCLE |
                          PSP_CTRL_SELECT | PSP_CTRL_START;

    br.sel = br.top = 0;
    br.hl = 0;
    layer_count = 0;
    push_layer(draw_browser, &br, 1);
    if (load_games(refresh) < 0) {
        send_log();
        char msg[120];
        snprintf(msg, sizeof msg, "%s", toast);
        toast[0] = 0;
        if (message(RED, "Cannot load the game list", msg, "", "X:Retry|START:Exit",
                    PSP_CTRL_CROSS | PSP_CTRL_START) & PSP_CTRL_START)
            quit();
        return;
    }

    int last_sel = -1;
    u64 sel_since = 0;
    for (;;) {
        if (br.sel >= view_count)
            br.sel = view_count ? view_count - 1 : 0;
        if (br.sel < br.top)
            br.top = br.sel;
        if (br.sel >= br.top + LIST_ROWS)
            br.top = br.sel - LIST_ROWS + 1;
        if (br.sel != last_sel) {
            last_sel = br.sel;
            sel_since = now_us();
        }
        present();

        u32 b = pressed() & keys_used;
        if (!b) {
            /* idle work, one step per frame: icon of the selection (once it
             * stays put), then the next page of the list, then nearby icons */
            if (old_buttons & keys_used)
                continue;
            int settled = now_us() - sel_since > 200 * 1000;
            if (settled && view_count && !icon_find(games[view[br.sel]].folder))
                icon_fetch(games[view[br.sel]].folder);
            else if (game_count < game_total && !load_failed)
                load_page(0);
            else if (settled && view_count) {
                for (int d = 1; d <= 2; d++) {
                    int n = br.sel + d < view_count ? br.sel + d : -1;
                    if (n >= 0 && !icon_find(games[view[n]].folder)) {
                        icon_fetch(games[view[n]].folder);
                        break;
                    }
                }
            }
            continue;
        }
        if (b & PSP_CTRL_START) {
            if (main_menu() == ACT_RELOAD)
                return;
            continue;
        }
        if (b & PSP_CTRL_TRIANGLE)
            return;                             /* reload list */
        if (b & PSP_CTRL_SELECT) {
            search();
            br.sel = br.top = 0;
            br.hl = 0;
            continue;
        }
        if (b & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)) {
            load_all();                         /* tab counts need the whole list */
            tab = (tab + (b & PSP_CTRL_RTRIGGER ? 1 : 2)) % 3;
            build_view();
            br.sel = br.top = 0;
            br.hl = 0;
            continue;
        }
        if ((b & PSP_CTRL_CIRCLE) && query[0]) {
            query[0] = 0;
            build_view();
            br.sel = br.top = 0;
            br.hl = 0;
            continue;
        }
        if (!view_count)
            continue;
        int sel = br.sel;
        if (b & PSP_CTRL_UP) sel = sel > 0 ? sel - 1 : view_count - 1;
        if (b & PSP_CTRL_DOWN) sel = sel < view_count - 1 ? sel + 1 : 0;
        if (b & PSP_CTRL_LEFT) sel = sel > LIST_ROWS ? sel - LIST_ROWS : 0;
        if (b & PSP_CTRL_RIGHT) sel = sel + LIST_ROWS < view_count ? sel + LIST_ROWS : view_count - 1;
        if (b & PSP_CTRL_SQUARE) {
            games[view[sel]].marked ^= 1;
            if (sel < view_count - 1)
                sel++;                          /* like file managers: mark and move on */
        }
        if ((sel == 0 && br.sel == view_count - 1) || (sel == view_count - 1 && br.sel == 0)) {
            br.top = sel < LIST_ROWS ? 0 : sel - LIST_ROWS + 1;   /* wrapped: jump, don't slide */
            br.hl = (float)(sel - br.top);
        }
        br.sel = sel;
        if (b & PSP_CTRL_CROSS) {
            int count = 0, n = 0, res = DL_OK;
            for (int i = 0; i < game_count; i++)
                count += games[i].marked;
            int only_current = count == 0;
            if (only_current)
                count = 1;
            if (cfg_ask_dest && !choose_dest())
                continue;
            if (only_current)
                games[view[br.sel]].marked = 1;
            for (int i = 0; i < game_count && res != DL_CANCEL; i++)
                if (games[i].marked)
                    res = download_game(&games[i], ++n, count);
            free_bytes = free_space();
            build_view();
            if (res == DL_OK) {
                char where[120];
                snprintf(where, sizeof where, "Saved in %s/PSP/GAME%s%s", cfg_root, cfg_dest[0] ? "/" : "", cfg_dest);
                message(GREEN, "Download finished", where, "Find it in the XMB under Game.",
                        "X:OK", PSP_CTRL_CROSS);
            }
        }
    }
}

int main(int argc, char *argv[])
{
    setup_callbacks();
    scePowerSetClockFrequency(333, 333, 166);   /* faster UI and transfers */
    t_start = now_us();
    screen_init();
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);

    if (argc > 0 && argv[0] && strrchr(argv[0], '/')) {
        snprintf(app_dir, sizeof app_dir, "%s", argv[0]);
        *strrchr(app_dir, '/') = 0;
    }
    log_open();
    status_begin("Starting");
    if (!load_config()) {
        status_line(0, RED, "config.txt not found in");
        status_line(1, RED, "%s", app_dir);
        status.busy = 0;
        fatal("Copy config.txt next to EBOOT.PBP.");
    }
    lg("config: server %s port %d root %s dest \"%s\" password %s netpool %d KB rcvbuf %d KB",
       cfg_server, cfg_port, cfg_root, cfg_dest, cfg_password[0] ? "set" : "none", cfg_netpool, cfg_rcvbuf);

    write_buf[0] = malloc(WRITE_BUF);
    write_buf[1] = malloc(WRITE_BUF);
    if (!write_buf[0] || !write_buf[1])
        fatal("Out of memory.");

    go_online();                                /* Wi-Fi or USB through a PC */
    send_log();                                 /* start of session in psp-client.log */
    browser(0);
    for (;;)
        browser(1);                             /* reload: server rescans too */
    return 0;
}
