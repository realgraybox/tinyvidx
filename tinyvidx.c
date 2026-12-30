/*
 * tinyvidx.c - a small X11 video player around tinyvid
 *
 * The window has the picture, a playlist beside it and controls below. Each
 * file is played by one tinyvid process inside the window (tinyvid -w ID),
 * which takes commands on stdin (-c) and reports on stderr (-t). Fullscreen
 * shows the picture only, with tinyvid's own keys, clicks and messages.
 *
 *   tinyvidx [-c rcfile] [-d] [-e] [-f] [-n] [file | folder | playlist.m3u ...]
 *
 * An InputOnly window (the shield) lies over the picture: X would otherwise
 * give tinyvid's window the mouse, and the keys too while the pointer is
 * over it. So all input comes here, and what is tinyvid's is passed on.
 *
 * Needs Xlib only. Text: xbmfont (built in, UTF-8). File dialog: xfileselect,
 * in a child process so playing goes on while it is open. Drag and drop: XDND
 * v5 target, from xpmdnd. Playlist, dialog and drop code: from tinyplayx.
 *
 * zlib License - see LICENSE.
 */
#define _POSIX_C_SOURCE 200809L
/* 64-bit inode numbers and file sizes in 32-bit builds too (videos over
   2 GB; overlayfs, XFS and btrfs inode numbers). Where the C library has no
   large-file support, xfileselect's own functions get around it; they are
   used in path_is_dir() and add_dir() only. */
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#define _DEFAULT_SOURCE         /* d_type in xfileselect (glibc, musl) */
#define _BSD_SOURCE             /* the same for older uClibc */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
/* SA_RESTART is POSIX 2008; old uClibc hides it */
#ifndef SA_RESTART
#define SA_RESTART 0x10000000
#endif

#define XBMFONT_STATIC
#define XBMFONT_IMPLEMENTATION
#include "xbmfont.h"
#include "fonts/xbf_fixed_6x13.h"
#ifdef XP_ALL_FONTS
#include "fonts/xbf_fixed_7x14.h"
#include "fonts/xbf_fixed_9x15.h"
#include "fonts/xbf_fixed_10x20.h"
#endif

#define XP_NAME "tinyvidx"
#define XP_VERSION "0.1.1"
#define DOT "   \xC2\xB7   "

static const struct { const char *name; const xbf_font *font; } fonts[] = {
    { "6x13", &xbf_fixed_6x13 },
#ifdef XP_ALL_FONTS
    { "7x14", &xbf_fixed_7x14 }, { "9x15", &xbf_fixed_9x15 }, { "10x20", &xbf_fixed_10x20 },
#endif
};
#define NFONTS (int)(sizeof fonts / sizeof *fonts)

/* ------------------------------------------------------------------------- */
/* Settings (rc file)                                                        */
/* ------------------------------------------------------------------------- */

enum { C_BG, C_FG, C_DIM, C_ACCENT, C_SEL_BG, C_SEL_FG, C_PANEL_BG, C_PANEL_FG,
       C_BTN_BG, C_BTN_FG, C_BTN_HOVER, C_BTN_ON, C_STATUS_BG, C_STATUS_FG,
       C_ERROR, C_BORDER, NCOL };
static const char *const col_key[NCOL] = {
    "background", "foreground", "dim", "accent", "select_bg", "select_fg",
    "panel_bg", "panel_fg", "button_bg", "button_fg", "button_hover",
    "button_on", "status_bg", "status_fg", "error", "border" };
static char col_str[NCOL][40] = {
    "#1c1c1c", "#d0d0d0", "#808080", "#5a9ae0", "#3a3a3a", "#ffffff",
    "#262626", "#ffffff", "#363636", "#e0e0e0", "#4a4a4a",
    "#2f5f8f", "#262626", "#b0b0b0", "#ff7a6a", "#444444" };
static unsigned long col[NCOL];

enum { REP_OFF, REP_ALL, REP_ONE };
static const char *const rep_name[3] = { "off", "all", "one" };

static struct {
    char engine[PATH_MAX];
    char backend[16];           /* "" = tinyvid's own choice */
    char font[16];
    int  scale;                 /* 0 = from the screen height */
    int  width, height;         /* window at start, for a 13 px font */
    int  list_width;            /* playlist, for a 13 px font */
    int  playlist;              /* show it at start (without saved state) */
    int  click_pause;           /* click on the picture: 1 pause, 0 jump */
    int  volume;                /* percent at start (without saved state) */
    int  repeat, shuffle;
    int  resume;                /* go on where a film was left */
    int  remember;              /* keep the playlist between sessions */
    int  single_instance;       /* files opened go to the tinyvidx running */
    int  message_time;          /* seconds */
    char extensions[256];
    char start_dir[PATH_MAX];
} cfg;                          /* defaults: set_defaults() (keeps 8 KB of
                                   zeros out of the binary's data) */

static void set_defaults(void)
{
    strcpy(cfg.engine, "tinyvid");
    strcpy(cfg.font, "6x13");
    cfg.scale = 1;
    cfg.width = 860;            /* with the playlist: a 640x360 picture */
    cfg.height = 442;
    cfg.list_width = 219;
    cfg.playlist = 1;
    cfg.click_pause = 1;
    cfg.volume = 100;
    cfg.resume = 1;
    cfg.remember = 1;
    cfg.single_instance = 1;
    cfg.message_time = 5;
    strcpy(cfg.extensions, ".avi,.divx,.mp4,.m4v,.mov,.qt,.wmv,.asf,.mpg,.mpeg,.vob,.dat,.m1v,.m2v,.mpv");
}

/* The file dialog, from https://github.com/realgraybox/xfileselect, unmodified
   in its own folder. It takes its colours from the same settings. */
#define FC_NO_XBMFONT_IMPLEMENTATION
#define FC_FONT              xbf_fixed_6x13
#define FC_DEFAULT_WIDTH     520
#define FC_DEFAULT_HEIGHT    360
#define FC_HEADER_BG_COLOR   col_str[C_PANEL_BG]
#define FC_HEADER_FG_COLOR   col_str[C_PANEL_FG]
#define FC_LIST_BG_COLOR     col_str[C_BG]
#define FC_LIST_FG_COLOR     col_str[C_FG]
#define FC_LIST_SEL_BG_COLOR col_str[C_SEL_BG]
#define FC_LIST_SEL_FG_COLOR col_str[C_SEL_FG]
#define FC_STATUS_BG_COLOR   col_str[C_STATUS_BG]
#define FC_STATUS_FG_COLOR   col_str[C_STATUS_FG]
#define FC_SEPARATOR_COLOR   col_str[C_BORDER]
#include "xfileselect/xfileselect.c"

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *path;
    int name_off, name_len;     /* file name without extension, for the list */
    unsigned char played;       /* shuffle: played in this round */
} Track;

static Display *dpy;
static int scr;
static Window win;
static Window vwin;             /* the picture: tinyvid's window is inside */
static Window shield;           /* InputOnly, over vwin: see the top */
static Window hwin;             /* the key help, over both; None: closed */
static Pixmap back;
static GC gc;
static xbf_ctx *tx;
static Cursor blank;            /* the pointer, hidden */
static Atom a_wm_protocols, a_wm_delete, a_net_wm_name, a_utf8;
static Atom a_net_wm_state, a_net_fullscreen;
static Atom a_instance, a_command;      /* single instance: selection, file list */
static int win_w, win_h, back_w, back_h;
static int need_draw = 1, quit_now;
static int fs, ewmh_fs;         /* fullscreen; the window manager does it */
static int save_x, save_y, save_w, save_h;      /* without one: the window before */

static Track *tr;
static int ntr, cap_tr;
static int cur = -1;            /* video playing or last played; -1 none */
static int next_after;          /* where to go on after cur was removed */
static int sel, top;
static int hist[256], nhist;    /* videos played, for back in shuffle */

static pid_t player;            /* 0 = none */
static int player_fd = -1;      /* its stderr */
static int player_in = -1;      /* its stdin */
static char perr[PATH_MAX + 512];
static int perr_n;
static char plast[512];         /* tinyvid's last other line, shown if it fails */
static char vinfo[256];         /* "720x304 25.000 fps XVID, ..." */
static int paused, muted, volume, fails;
static int saw_usage;           /* tinyvid printed its usage: too old */
static int help_on;             /* tinyvid's help is on the picture */
static long pos_ms, dur_ms;     /* as tinyvid reports them; dur 0: unknown */
static long long t_launch;      /* when this tinyvid was started */

#define NPLACES 100
static struct { char *path; long sec; } places[NPLACES];   /* newest first */
static int nplaces;

static pid_t dlg_pid;
static int dlg_fd = -1, dlg_kind, dlg_n;
static char dlg_buf[PATH_MAX];
static char last_dir[PATH_MAX];

static char msg_text[512];
static int msg_err;
static long long msg_until;

static int sig_pipe[2] = { -1, -1 };
static volatile sig_atomic_t got_quit;

static char rc_path[PATH_MAX], state_path[PATH_MAX];
static int show_list;

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static long long now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void msg(int err, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void msg(int err, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg_text, sizeof msg_text, fmt, ap);
    va_end(ap);
    msg_err = err;
    msg_until = now_ms() + (long long)cfg.message_time * (err ? 2000 : 1000);
    if (!dpy) fprintf(stderr, XP_NAME ": %s\n", msg_text);
    need_draw = 1;
}

static void copy(char *d, size_t n, const char *s)
{
    snprintf(d, n, "%s", s);
}

static char *trim(char *s)
{
    char *e;
    while (*s && isspace((unsigned char)*s)) s++;
    e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    return s;
}

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* RFC 3986 percent-decoding. '+' is a literal plus in URIs (not a space). */
static char *uri_decode(const char *in)
{
    size_t n = strlen(in), i, j = 0;
    char *out = malloc(n + 1);
    if (!out) return NULL;
    for (i = 0; i < n; i++) {
        if (in[i] == '%' && i + 2 < n && hexval(in[i+1]) >= 0 && hexval(in[i+2]) >= 0) {
            out[j++] = (char)(hexval(in[i+1]) << 4 | hexval(in[i+2]));
            i += 2;
        } else {
            out[j++] = in[i];
        }
    }
    out[j] = '\0';
    return out;
}

/* "~/x" -> "$HOME/x" */
static void expand_home(char *p, size_t n)
{
    const char *h = getenv("HOME");
    char t[PATH_MAX];
    if (p[0] == '~' && (p[1] == '/' || !p[1]) && h) {
        snprintf(t, sizeof t, "%s%s", h, p + 1);
        copy(p, n, t);
    }
}

/* Path relative to `dir` (or the current folder) made absolute */
static void absolute(char *out, size_t n, const char *dir, const char *p)
{
    char cwd[PATH_MAX];
    if (p[0] == '/') { copy(out, n, p); return; }
    if (!dir) dir = getcwd(cwd, sizeof cwd) ? cwd : ".";
    snprintf(out, n, "%s/%s", dir, p[0] == '.' && p[1] == '/' ? p + 2 : p);
}

static int path_is_dir(const char *p)       /* 1 folder, 0 other, -1 error (errno) */
{
    int dir;
    long long size;
    return fc_stat(p, &dir, &size) ? -1 : dir;
}

static void mkdirs(const char *path)        /* every folder above path */
{
    char t[PATH_MAX], *s;
    copy(t, sizeof t, path);
    for (s = t + 1; *s; s++)
        if (*s == '/') { *s = '\0'; mkdir(t, 0755); *s = '/'; }
}

/* Natural order: "2 x" before "10 x", case ignored */
static int natcmp(const char *a, const char *b)
{
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            const char *ea, *eb;
            while (*a == '0' && isdigit((unsigned char)a[1])) a++;
            while (*b == '0' && isdigit((unsigned char)b[1])) b++;
            for (ea = a; isdigit((unsigned char)*ea); ea++) ;
            for (eb = b; isdigit((unsigned char)*eb); eb++) ;
            if (ea - a != eb - b) return (int)(ea - a) - (int)(eb - b);
            for (; a < ea; a++, b++) if (*a != *b) return *a - *b;
        } else {
            int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
            if (ca != cb) return ca - cb;
            a++, b++;
        }
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static int put_utf8(char *o, int room, unsigned long cp)
{
    if (cp < 0x80 && room > 1) { o[0] = (char)cp; return 1; }
    if (cp < 0x800 && room > 2) {
        o[0] = (char)(0xC0 | cp >> 6); o[1] = (char)(0x80 | (cp & 63)); return 2;
    }
    if (cp < 0x10000 && room > 3) {
        o[0] = (char)(0xE0 | cp >> 12); o[1] = (char)(0x80 | (cp >> 6 & 63));
        o[2] = (char)(0x80 | (cp & 63)); return 3;
    }
    if (cp < 0x110000 && room > 4) {
        o[0] = (char)(0xF0 | cp >> 18); o[1] = (char)(0x80 | (cp >> 12 & 63));
        o[2] = (char)(0x80 | (cp >> 6 & 63)); o[3] = (char)(0x80 | (cp & 63)); return 4;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* rc file                                                                   */
/* ------------------------------------------------------------------------- */

static int parse_bool(const char *v)
{
    return !strcasecmp(v, "1") || !strcasecmp(v, "yes") || !strcasecmp(v, "on") ||
           !strcasecmp(v, "true");
}

static void set_option(const char *k, char *v, const char *where, int line)
{
    int i;
    for (i = 0; i < NCOL; i++) {
        if (strcmp(k, col_key[i])) continue;
        if (v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) snprintf(col_str[i], sizeof col_str[i], "#%s", v + 2);
        else copy(col_str[i], sizeof col_str[i], v);
        return;
    }
    if (!strcmp(k, "engine")) { copy(cfg.engine, sizeof cfg.engine, v); expand_home(cfg.engine, sizeof cfg.engine); }
    else if (!strcmp(k, "backend")) copy(cfg.backend, sizeof cfg.backend, strcmp(v, "auto") ? v : "");
    else if (!strcmp(k, "font")) copy(cfg.font, sizeof cfg.font, v);
    else if (!strcmp(k, "scale")) cfg.scale = strcmp(v, "auto") ? clampi(atoi(v), 1, 8) : 0;
    else if (!strcmp(k, "width")) cfg.width = clampi(atoi(v), 320, 8000);
    else if (!strcmp(k, "height")) cfg.height = clampi(atoi(v), 200, 8000);
    else if (!strcmp(k, "list_width")) cfg.list_width = clampi(atoi(v), 120, 2000);
    else if (!strcmp(k, "playlist")) cfg.playlist = parse_bool(v);
    else if (!strcmp(k, "click")) cfg.click_pause = strcmp(v, "jump") != 0;
    else if (!strcmp(k, "volume")) cfg.volume = clampi(atoi(v), 0, 100);
    else if (!strcmp(k, "repeat")) cfg.repeat = !strcmp(v, "all") ? REP_ALL : !strcmp(v, "one") ? REP_ONE : REP_OFF;
    else if (!strcmp(k, "shuffle")) cfg.shuffle = parse_bool(v);
    else if (!strcmp(k, "resume")) cfg.resume = parse_bool(v);
    else if (!strcmp(k, "remember")) cfg.remember = parse_bool(v);
    else if (!strcmp(k, "single_instance")) cfg.single_instance = parse_bool(v);
    else if (!strcmp(k, "message_time")) cfg.message_time = clampi(atoi(v), 1, 60);
    else if (!strcmp(k, "extensions")) copy(cfg.extensions, sizeof cfg.extensions, v);
    else if (!strcmp(k, "start_dir")) { copy(cfg.start_dir, sizeof cfg.start_dir, v); expand_home(cfg.start_dir, sizeof cfg.start_dir); }
    else msg(1, "%s:%d: unknown setting \"%s\"", where, line, k);
}

static void read_rc(const char *path, int must)
{
    FILE *f = fopen(path, "r");
    char l[PATH_MAX + 64], *k, *v, *eq;
    int line = 0;
    if (!f) {
        if (must) msg(1, "%s: %s", path, strerror(errno));
        return;
    }
    while (fgets(l, sizeof l, f)) {
        line++;
        k = trim(l);
        if (!*k || *k == '#' || *k == ';') continue;
        if (!(eq = strchr(k, '='))) { msg(1, "%s:%d: no '='", path, line); continue; }
        *eq = '\0';
        k = trim(k);
        v = trim(eq + 1);
        for (eq = v; *eq; eq++)                 /* "value  # comment" */
            if (*eq == '#' && eq > v && isspace((unsigned char)eq[-1])) { *eq = '\0'; v = trim(v); break; }
        if (v[0] == '"' && v[1] && v[strlen(v) - 1] == '"') { v[strlen(v) - 1] = '\0'; v++; }
        set_option(k, v, path, line);
    }
    fclose(f);
}

static void dump_rc(FILE *f)
{
    int i;
    fprintf(f, "# " XP_NAME " " XP_VERSION " settings: key = value. Lines starting with # are comments;\n"
               "# so is the rest of a line after a space and #.\n"
               "# Read from $TINYVIDXRC, else $XDG_CONFIG_HOME/tinyvidx/tinyvidxrc\n"
               "# (~/.config/tinyvidx/tinyvidxrc), else ~/.tinyvidxrc.\n\n"
               "# the player: tinyvid (looked for beside tinyvidx, then in PATH) or a path to it\n"
               "engine = %s\n", cfg.engine);
    fprintf(f, "# auto, pulse, oss or tinyalsa\nbackend = %s\n", cfg.backend[0] ? cfg.backend : "auto");
    fprintf(f, "# built-in fonts:");
    for (i = 0; i < NFONTS; i++) fprintf(f, " %s", fonts[i].name);
    fprintf(f, " (make ALL_FONTS=1 for all)\nfont = %s\n", cfg.font);
    fprintf(f, "# whole-number font scaling, or auto (from the screen height)\nscale = ");
    if (cfg.scale) fprintf(f, "%d\n", cfg.scale); else fprintf(f, "auto\n");
    fprintf(f, "# window size at start, whatever the video's size, and the playlist's width;\n"
               "# for a 13 px font, growing with it\nwidth = %d\nheight = %d\nlist_width = %d\n",
            cfg.width, cfg.height, cfg.list_width);
    fprintf(f, "# show the playlist, when there is no saved session\nplaylist = %d\n", cfg.playlist);
    fprintf(f, "# a click on the picture in the window: pause, or jump (as in fullscreen)\nclick = %s\n",
            cfg.click_pause ? "pause" : "jump");
    fprintf(f, "# volume in percent at start, when there is no saved session\nvolume = %d\n", cfg.volume);
    fprintf(f, "# off, all or one\nrepeat = %s\nshuffle = %d\n", rep_name[cfg.repeat], cfg.shuffle);
    fprintf(f, "# go on where a video was left\nresume = %d\n", cfg.resume);
    fprintf(f, "# keep the playlist, volume and places in videos between sessions\nremember = %d\n", cfg.remember);
    fprintf(f, "# files opened while tinyvidx runs (file manager, menu) go to it\n"
               "# instead of starting another one; -n starts another anyway\nsingle_instance = %d\n",
            cfg.single_instance);
    fprintf(f, "# seconds a message stays in the bottom bar (errors twice as long)\nmessage_time = %d\n", cfg.message_time);
    fprintf(f, "# files added from folders (a file named on its own plays whatever its name)\nextensions = %s\n", cfg.extensions);
    fprintf(f, "# first folder of the file dialog; empty = home\nstart_dir = %s\n\n", cfg.start_dir);
    fprintf(f, "# Colours: #rrggbb, 0xrrggbb or an X colour name. The file dialog uses them too.\n");
    for (i = 0; i < NCOL; i++) fprintf(f, "%-12s = %s\n", col_key[i], col_str[i]);
}

static void config_paths(void)
{
    const char *h = getenv("HOME"), *x = getenv("XDG_CONFIG_HOME");
    char dir[PATH_MAX];
    if (!h) h = ".";
    if (x && *x) snprintf(dir, sizeof dir, "%s/tinyvidx", x);
    else snprintf(dir, sizeof dir, "%s/.config/tinyvidx", h);
    snprintf(state_path, sizeof state_path, "%s/state.m3u", dir);
    if (!rc_path[0]) {
        const char *e = getenv("TINYVIDXRC");
        if (e && *e) copy(rc_path, sizeof rc_path, e);
        else {
            snprintf(rc_path, sizeof rc_path, "%s/tinyvidxrc", dir);
            if (access(rc_path, R_OK)) snprintf(rc_path, sizeof rc_path, "%s/.tinyvidxrc", h);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Places in videos: where each was left                                     */
/* ------------------------------------------------------------------------- */

static long take_place(const char *path)    /* seconds, 0: none; forgets it */
{
    int i;
    long s;
    for (i = 0; i < nplaces; i++) {
        if (strcmp(places[i].path, path)) continue;
        s = places[i].sec;
        free(places[i].path);
        nplaces--;
        memmove(places + i, places + i + 1, (size_t)(nplaces - i) * sizeof *places);
        return s;
    }
    return 0;
}

static void keep_place(const char *path, long sec)
{
    char *p;
    take_place(path);
    if (!cfg.resume || !(p = strdup(path))) return;
    if (nplaces == NPLACES) free(places[--nplaces].path);
    memmove(places + 1, places, (size_t)nplaces * sizeof *places);
    places[0].path = p;
    places[0].sec = sec;
    nplaces++;
}

/* ------------------------------------------------------------------------- */
/* Playlist                                                                  */
/* ------------------------------------------------------------------------- */

static int ext_ok(const char *path)
{
    const char *e = strrchr(base_name(path), '.'), *p = cfg.extensions;
    size_t n;
    if (!e) return 0;
    n = strlen(e);
    while (*p) {
        const char *q = strchr(p, ',');
        size_t l = q ? (size_t)(q - p) : strlen(p);
        if (l == n && !strncasecmp(p, e, n)) return 1;
        p += l + (q != NULL);
    }
    return 0;
}

static int is_m3u(const char *p)
{
    const char *e = strrchr(base_name(p), '.');
    return e && (!strcasecmp(e, ".m3u") || !strcasecmp(e, ".m3u8"));
}

static int add_track(const char *path)
{
    Track *t;
    const char *b, *e;
    if (ntr == cap_tr) {
        int nc = cap_tr ? cap_tr * 2 : 64;
        Track *n = realloc(tr, (size_t)nc * sizeof *tr);
        if (!n) return 0;
        tr = n;
        cap_tr = nc;
    }
    t = &tr[ntr];
    if (!(t->path = strdup(path))) return 0;
    b = base_name(t->path);
    e = strrchr(b, '.');
    t->name_off = (int)(b - t->path);
    t->name_len = e && e > b ? (int)(e - b) : (int)strlen(b);
    t->played = 0;
    ntr++;
    need_draw = 1;
    return 1;
}

static int load_m3u(const char *path, int state);
static void scan_progress(void);
static long long scan_next;     /* 0: a scan starts; then when to show progress */

/* names[] entries are "T" + name, T the entry's FC_DT_* type: sorted by name */
static int natcmp_typed(const void *x, const void *y)
{
    return natcmp(*(char *const *)x + 1, *(char *const *)y + 1);
}

/* A folder, recursively, in natural order. The type of each entry comes
   with the folder listing (getdents64), so a file costs no stat(); only
   links and entries of unknown type are looked at. */
static int add_dir(const char *path, int depth)
{
    FCDir *d;
    const char *name;
    char **names = NULL, buf[PATH_MAX];
    int n = 0, cap = 0, i, added = 0, type;
    if (depth > 16 || !(d = fc_dir_open(path))) return 0;
    while ((name = fc_dir_next(d, &type))) {         /* getdents64 (xfileselect) */
        size_t l;
        if (name[0] == '.') continue;
        if (n == cap) {
            char **nn = realloc(names, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *names);
            if (!nn) break;
            names = nn;
        }
        l = strlen(name);
        if (!(names[n] = malloc(l + 2))) break;
        names[n][0] = (char)type;
        memcpy(names[n] + 1, name, l + 1);
        n++;
    }
    fc_dir_close(d);
    qsort(names, (size_t)n, sizeof *names, natcmp_typed);
    for (i = 0; i < n; i++) {
        int t = (unsigned char)names[i][0];
        snprintf(buf, sizeof buf, "%s/%s", path, names[i] + 1);
        free(names[i]);
        if (t == FC_DT_DIR) added += add_dir(buf, depth + 1);
        else if (t != FC_DT_UNKNOWN && t != FC_DT_LNK) added += ext_ok(buf) && add_track(buf);
        else if (path_is_dir(buf) > 0) added += add_dir(buf, depth + 1);     /* link, or type unknown */
        else added += ext_ok(buf) && add_track(buf);
        scan_progress();
    }
    free(names);
    return added;
}

/* A file, a folder or a playlist.
   explicit: a file named by the user plays whatever its extension. */
static int add_path(const char *path, int explicit, int depth)
{
    int dir = path_is_dir(path);
    if (dir < 0) {
        msg(1, "%s: %s", base_name(path), strerror(errno));
        return 0;
    }
    if (dir) return add_dir(path, depth);
    if (is_m3u(path)) return load_m3u(path, 0);
    if (explicit || ext_ok(path)) return add_track(path);
    return 0;
}

/* Add a path given by the user: made absolute first */
static int add_user_path(const char *p)
{
    char abs[PATH_MAX];
    absolute(abs, sizeof abs, NULL, p);
    return add_path(abs, 1, 0);
}

/* state != 0: the session file, with its #TINYVIDX lines */
static int load_m3u(const char *path, int state)
{
    FILE *f = fopen(path, "r");
    char l[PATH_MAX + 64], dir[PATH_MAX], abs[PATH_MAX], *s, *slash;
    int added = 0, missing = 0;
    if (!f) {
        if (!state) msg(1, "%s: %s", base_name(path), strerror(errno));
        return 0;
    }
    copy(dir, sizeof dir, path);
    if ((slash = strrchr(dir, '/'))) *slash = '\0';
    else copy(dir, sizeof dir, ".");
    while (fgets(l, sizeof l, f)) {
        s = trim(l);
        if (!strncmp(s, "\xEF\xBB\xBF", 3)) s += 3;
        if (state && !strncmp(s, "#TINYVIDX ", 10)) {
            /* "vol=N mute=N repeat=N shuffle=N cur=N sel=N top=N list=N", in this order */
            static const char *const keys[8] = { "vol=", "mute=", "repeat=", "shuffle=", "cur=", "sel=", "top=", "list=" };
            int v[8] = { 100, 0, 0, 0, -1, 0, 0, 1 }, k;
            char *q = s + 10;
            for (k = 0; k < 8; k++) {
                char *e = strstr(q, keys[k]);
                if (!e) break;
                v[k] = (int)strtol(e + strlen(keys[k]), &q, 10);
            }
            volume = clampi(v[0], 0, 100);
            muted = v[1] != 0;
            cfg.repeat = clampi(v[2], 0, 2);
            cfg.shuffle = v[3] != 0;
            cur = v[4];
            sel = v[5];
            top = v[6];
            show_list = v[7] != 0;
            continue;
        }
        if (state && !strncmp(s, "#TINYVIDX-DIR ", 14)) { copy(last_dir, sizeof last_dir, s + 14); continue; }
        if (state && !strncmp(s, "#TINYVIDX-AT ", 13)) {     /* "SECONDS PATH" */
            char *e;
            long sec = strtol(s + 13, &e, 10);
            if (sec > 0 && *e == ' ' && nplaces < NPLACES && (places[nplaces].path = strdup(e + 1)))
                places[nplaces++].sec = sec;
            continue;
        }
        if (!*s || *s == '#') continue;
        if (!strncmp(s, "file://", 7)) {
            char *p = s + 7, *dec;
            while (*p && *p != '/') p++;
            if ((dec = uri_decode(p))) { copy(abs, sizeof abs, dec); free(dec); }
        } else {
            absolute(abs, sizeof abs, dir, s);
        }
        if (access(abs, R_OK)) { missing++; continue; }
        added += path_is_dir(abs) > 0 ? add_path(abs, 0, 1) : add_track(abs);
    }
    fclose(f);
    if (missing && !state) msg(1, "%s: %d missing file%s skipped", base_name(path), missing, missing == 1 ? "" : "s");
    return added;
}

static int save_m3u(const char *path, int state)
{
    FILE *f;
    int i;
    mkdirs(path);
    if (!(f = fopen(path, "w"))) {
        if (!state) msg(1, "%s: %s", path, strerror(errno));
        return 0;
    }
    fprintf(f, "#EXTM3U\n");
    if (state) {
        fprintf(f, "#TINYVIDX vol=%d mute=%d repeat=%d shuffle=%d cur=%d sel=%d top=%d list=%d\n",
                volume, muted, cfg.repeat, cfg.shuffle, cur, sel, top, show_list);
        if (last_dir[0]) fprintf(f, "#TINYVIDX-DIR %s\n", last_dir);
        for (i = 0; i < nplaces; i++) fprintf(f, "#TINYVIDX-AT %ld %s\n", places[i].sec, places[i].path);
    }
    for (i = 0; i < ntr; i++) fprintf(f, "%s\n", tr[i].path);
    if (fclose(f)) {
        if (!state) msg(1, "%s: %s", path, strerror(errno));
        return 0;
    }
    return 1;
}

/* Index bookkeeping for removing / moving videos */
static int fix_removed(int idx, int i) { return idx == i ? -1 : idx > i ? idx - 1 : idx; }

static void remove_track(int i)
{
    int k, n = 0;
    if (i < 0 || i >= ntr) return;
    free(tr[i].path);
    memmove(tr + i, tr + i + 1, (size_t)(ntr - i - 1) * sizeof *tr);
    ntr--;
    if (cur == i) next_after = i;
    cur = fix_removed(cur, i);
    for (k = 0; k < nhist; k++)
        if ((hist[n] = fix_removed(hist[k], i)) >= 0) n++;
    nhist = n;
    if (sel > i || sel >= ntr) sel--;
    if (sel < 0) sel = 0;
    need_draw = 1;
}

static void clear_tracks(void)
{
    while (ntr) free(tr[--ntr].path);
    cur = -1;
    next_after = 0;
    sel = top = nhist = 0;
    need_draw = 1;
}

static int swap_idx(int idx, int a, int b) { return idx == a ? b : idx == b ? a : idx; }

static void move_track(int i, int d)
{
    int j = i + d, k;
    Track t;
    if (i < 0 || j < 0 || i >= ntr || j >= ntr) return;
    t = tr[i]; tr[i] = tr[j]; tr[j] = t;
    cur = swap_idx(cur, i, j);
    for (k = 0; k < nhist; k++) hist[k] = swap_idx(hist[k], i, j);
    sel = j;
    need_draw = 1;
}

/* Videos [from, ntr) were just appended: move them to position `at` */
static void rotate_in(int from, int at)
{
    int n = ntr - from, k;
    Track *tmp;
    if (n <= 0 || at >= from || at < 0 || !(tmp = malloc((size_t)n * sizeof *tmp))) return;
    memcpy(tmp, tr + from, (size_t)n * sizeof *tr);
    memmove(tr + at + n, tr + at, (size_t)(from - at) * sizeof *tr);
    memcpy(tr + at, tmp, (size_t)n * sizeof *tr);
    free(tmp);
    if (cur >= at) cur += n;
    if (next_after > at) next_after += n;
    for (k = 0; k < nhist; k++) if (hist[k] >= at) hist[k] += n;
    sel = at;
}

/* ------------------------------------------------------------------------- */
/* The player: one tinyvid process per video, inside vwin                    */
/* ------------------------------------------------------------------------- */

static void set_fullscreen(int on);

static void set_window_title(void)
{
    char t[600];
    if (player && cur >= 0)
        snprintf(t, sizeof t, "%.*s \xE2\x80\x94 " XP_NAME, tr[cur].name_len, tr[cur].path + tr[cur].name_off);
    else
        copy(t, sizeof t, XP_NAME);
    XChangeProperty(dpy, win, a_net_wm_name, a_utf8, 8, PropModeReplace,
                    (const unsigned char *)t, (int)strlen(t));
}

/* A command line to tinyvid; its answer comes as report lines */
static void cmd(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void cmd(const char *fmt, ...)
{
    char b[200];
    va_list ap;
    int n;
    if (player_in < 0) return;
    va_start(ap, fmt);
    n = vsnprintf(b, sizeof b - 1, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof b - 1) return;
    b[n++] = '\n';
    if (write(player_in, b, (size_t)n) < 0) { /* gone: player_ended() comes */ }
}

static long report_ms(const char *s)        /* "12.50" (whatever the locale) */
{
    char *e;
    long ms = strtol(s, &e, 10) * 1000;
    if (*e == '.' && isdigit((unsigned char)e[1])) {
        ms += (e[1] - '0') * 100;
        if (isdigit((unsigned char)e[2])) ms += (e[2] - '0') * 10;
    }
    return ms;
}

static void handle_player_line(char *l)
{
    static const char *const key[5] = { "time ", "length ", "volume ", "paused", "playing" };
    char *v, *p;
    int k;
    if (!*l) return;
    if (!strncmp(l, "usage:", 6)) saw_usage = 1;
    /* reports: "NAME: KEY ..." with NAME the player's, no space in it */
    v = l + strcspn(l, ": ");
    if (v[0] == ':' && v[1] == ' ') {
        v += 2;
        for (k = 0; k < 5; k++) {
            size_t n = strlen(key[k]);
            if (strncmp(v, key[k], n)) continue;
            v += n;
            if (k < 3 ? !isdigit((unsigned char)*v) : *v) break;
            if (k == 0) pos_ms = report_ms(v);
            else if (k == 1) dur_ms = report_ms(v);
            else if (k == 2) { volume = clampi(atoi(v), 0, 100); muted = strstr(v, "(muted)") != NULL; }
            else paused = k == 3;
            need_draw = 1;
            return;
        }
    }
    /* Other lines are for people and may change: the one about the file is
       shown as it is, the last one if tinyvid fails. */
    if (cur >= 0 && (p = strstr(l, tr[cur].path))) {     /* shorten the path */
        size_t pl = strlen(tr[cur].path);
        const char *b = tr[cur].path + tr[cur].name_off;
        if (p == l && p[pl] == ':' && strstr(p + pl, " fps ")) {
            copy(vinfo, sizeof vinfo, trim(p + pl + 1));
            need_draw = 1;
            return;
        }
        memmove(p + strlen(b), p + pl, strlen(p + pl) + 1);
        memcpy(p, b, strlen(b));
    }
    copy(plast, sizeof plast, l);
}

static void read_player(int all)
{
    ssize_t r;
    do {
        char *nl;
        if (player_fd < 0) return;
        r = read(player_fd, perr + perr_n, sizeof perr - 1 - (size_t)perr_n);
        if (r > 0) perr_n += (int)r;
        perr[perr_n] = '\0';
        while ((nl = strchr(perr, '\n'))) {
            *nl = '\0';
            handle_player_line(perr);
            perr_n -= (int)(nl + 1 - perr);
            memmove(perr, nl + 1, (size_t)perr_n + 1);
        }
        if (perr_n == (int)sizeof perr - 1) { handle_player_line(perr); perr_n = 0; }
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
            if (perr_n) { handle_player_line(perr); perr_n = 0; }
            close(player_fd);
            player_fd = -1;
            return;
        }
    } while (all && r > 0);
}

static void player_gone(void)       /* after it ended, however */
{
    player = 0;
    if (player_fd >= 0) { close(player_fd); player_fd = -1; }
    if (player_in >= 0) { close(player_in); player_in = -1; }
    perr_n = 0;
    paused = help_on = 0;
    pos_ms = dur_ms = 0;
    need_draw = 1;
}

/* Stop tinyvid and wait for it, so the sound device is free again */
static void stop_player(void)
{
    if (player > 0) {
        int i, st;
        if (cur >= 0) {             /* worth going on from here later? */
            if (dur_ms >= 60000 && pos_ms >= 10000 && pos_ms < dur_ms - 15000)
                keep_place(tr[cur].path, pos_ms / 1000);
            else take_place(tr[cur].path);
        }
        cmd("quit");
        for (i = 0; i < 300 && waitpid(player, &st, WNOHANG) != player; i++) {
            if (i == 200) { kill(player, SIGTERM); kill(player, SIGCONT); }     /* stopped, or stuck */
            sleep_ms(5);
        }
        if (i == 300) { kill(player, SIGKILL); waitpid(player, &st, 0); }
    }
    player_gone();
}

static void hist_push(int i)
{
    if (nhist && hist[nhist - 1] == i) return;
    if (nhist == (int)(sizeof hist / sizeof *hist)) memmove(hist, hist + 1, --nhist * sizeof *hist);
    hist[nhist++] = i;
}

static void ensure_visible(int i);

/* tinyvid beside this program (an unpacked archive), else as set */
static const char *engine_path(void)
{
    static char p[PATH_MAX + 64];
    ssize_t n;
    char *s;
    if (strchr(cfg.engine, '/')) return cfg.engine;
    n = readlink("/proc/self/exe", p, PATH_MAX - 1);
    if (n > 0) {
        p[n] = '\0';
        if ((s = strrchr(p, '/')) && strlen(cfg.engine) < 60) {
            strcpy(s + 1, cfg.engine);
            if (!access(p, X_OK)) return p;
        }
    }
    return cfg.engine;
}

/* Start video i, where it was left if it was */
static void play(int i, int push)
{
    int out[2], in[2], a = 0;
    char vol[8], start[24], id[24], *argv[20];
    long at;
    pid_t parent = getpid();

    stop_player();
    if (i < 0 || i >= ntr) { cur = -1; set_window_title(); return; }
    if (sel == cur || cur < 0) { sel = i; ensure_visible(i); }   /* selection follows */
    cur = i;
    next_after = i + 1;
    tr[i].played = 1;
    if (push) hist_push(i);
    at = cfg.resume ? take_place(tr[i].path) : 0;

    snprintf(vol, sizeof vol, "%d", volume);
    snprintf(id, sizeof id, "0x%lx", (unsigned long)vwin);
    argv[a++] = (char *)engine_path();
    argv[a++] = "-t";
    argv[a++] = "-c";
    argv[a++] = "-w"; argv[a++] = id;
    argv[a++] = "-v"; argv[a++] = vol;
    if (muted) argv[a++] = "-m";
    if (at > 0) {
        snprintf(start, sizeof start, "%ld", at);
        argv[a++] = "-s"; argv[a++] = start;
    }
    if (cfg.backend[0]) { argv[a++] = "-b"; argv[a++] = cfg.backend; }
    argv[a++] = "--";
    argv[a++] = tr[i].path;
    argv[a] = NULL;

    if (pipe(out)) { msg(1, "pipe: %s", strerror(errno)); return; }
    if (pipe(in)) { msg(1, "pipe: %s", strerror(errno)); close(out[0]); close(out[1]); return; }
    XSync(dpy, False);                      /* vwin exists, with its size */
    player = fork();
    if (player < 0) {
        msg(1, "fork: %s", strerror(errno));
        player = 0;
        close(out[0]); close(out[1]); close(in[0]); close(in[1]);
        return;
    }
    if (!player) {
        signal(SIGCHLD, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);           /* ignored here, not in the player */
#ifdef PR_SET_PDEATHSIG
        prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
        if (getppid() != parent) _exit(1);  /* we died before prctl() took */
        dup2(in[0], 0);
        dup2(out[1], 2);
        close(in[0]); close(in[1]); close(out[0]); close(out[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(out[1]);
    close(in[0]);
    player_fd = out[0];
    player_in = in[1];
    fcntl(player_fd, F_SETFL, O_NONBLOCK);
    fcntl(player_in, F_SETFL, O_NONBLOCK);  /* never hang on a stopped player */
    fcntl(player_fd, F_SETFD, FD_CLOEXEC);
    fcntl(player_in, F_SETFD, FD_CLOEXEC);
    t_launch = now_ms();
    pos_ms = at * 1000;
    saw_usage = 0;
    plast[0] = vinfo[0] = '\0';
    if (at > 0)
        msg(0, "Going on at %ld:%02ld:%02ld" DOT "Back (b) starts it over", at / 3600, at / 60 % 60, at % 60);
    set_window_title();
    XClearWindow(dpy, vwin);                /* no "drop here" under the video */
    need_draw = 1;
}

static void stop(void)              /* and nothing plays after it */
{
    stop_player();
    set_window_title();
    if (fs) set_fullscreen(0);
    XClearArea(dpy, vwin, 0, 0, 0, 0, True);
}

static void pause_toggle(void)
{
    if (player) cmd("toggle");
    else if (ntr) play(cur >= 0 && sel == cur ? cur : clampi(sel, 0, ntr - 1), 1);
    else msg(0, "Nothing to play: drop videos here, or add some");
}

static void seek_to(long ms)
{
    if (!player) return;
    if (ms < 0) ms = 0;
    if (dur_ms && ms > dur_ms) ms = dur_ms;
    cmd("seek %ld.%02ld", ms / 1000, ms % 1000 / 10);
    pos_ms = ms;                    /* until it reports */
    need_draw = 1;
}

static void set_volume(int v)
{
    v = clampi(v, 0, 100);
    if (player) cmd("volume %d", v);
    else muted = 0;
    volume = v;
    need_draw = 1;
}

static void mute_toggle(void)
{
    if (player) cmd("mute");
    else muted = !muted;
    need_draw = 1;
}

/* ------------------------------------------------------------------------- */
/* Going from video to video                                                 */
/* ------------------------------------------------------------------------- */

static int pick_shuffled(int wrap)
{
    int i, left = 0, k;
    for (i = 0; i < ntr; i++) left += !tr[i].played && i != cur;
    if (!left) {
        if (!wrap) return -1;
        for (i = 0; i < ntr; i++) tr[i].played = i == cur;
        left = ntr - (cur >= 0);
        if (!left) return cur;
    }
    k = rand() % left;
    for (i = 0; i < ntr; i++)
        if (!tr[i].played && i != cur && !k--) return i;
    return -1;
}

/* manual: n / Next pressed (wraps at the end); otherwise the video ended */
static void next(int manual)
{
    int n;
    if (!ntr) { stop(); return; }
    if (!manual && cfg.repeat == REP_ONE && cur >= 0) { play(cur, 0); return; }
    if (cfg.shuffle) n = pick_shuffled(manual || cfg.repeat != REP_OFF);
    else {
        n = cur >= 0 ? cur + 1 : next_after;
        if (n >= ntr) n = manual || cfg.repeat != REP_OFF ? 0 : -1;
    }
    if (n < 0) {
        stop();
        if (!msg_err || msg_until < now_ms()) msg(0, "End of playlist");
        return;
    }
    play(n, 1);
}

static void prev(void)
{
    int p;
    if (!ntr) return;
    if (player && pos_ms > 3000) { seek_to(0); return; }
    if (cfg.shuffle && nhist > 1) {
        nhist--;
        play(hist[nhist - 1], 0);
        return;
    }
    p = cur >= 0 ? cur - 1 : next_after - 1;
    if (p < 0) p = ntr - 1;
    play(p, 1);
}

static void player_ended(int st)
{
    int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    /* ended by a signal from outside (tinyctl.sh stop, kill): our own stops
       never come here, stop_player() waits for them itself */
    int outside = WIFSIGNALED(st) && (WTERMSIG(st) == SIGTERM || WTERMSIG(st) == SIGINT ||
                                      WTERMSIG(st) == SIGHUP || WTERMSIG(st) == SIGKILL);
    read_player(1);
    player_gone();
    if (outside) {
        msg(0, "Stopped from outside");
        fails = 0;
        stop();
        return;
    }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 127) {
        msg(1, "%s" DOT "set engine in %s", plast, rc_path);
        stop();
        return;
    }
    if (!ok && saw_usage && now_ms() - t_launch < 3000) {
        msg(1, "This tinyvid has no -w or -c: tinyvidx needs tinyvid 1.1.0 or newer");
        stop();
        return;
    }
    if (ok) fails = 0;
    else {
        if (WIFSIGNALED(st)) msg(1, "tinyvid crashed (signal %d)", WTERMSIG(st));
        else if (plast[0]) msg(1, "%s", plast);
        else msg(1, "tinyvid ended with status %d", WEXITSTATUS(st));
        if (++fails >= ntr || fails >= 10 || cfg.repeat == REP_ONE) {
            fails = 0;
            stop();
            return;
        }
    }
    next(0);
}

/* ------------------------------------------------------------------------- */
/* File dialog, in a child process so that playing goes on                   */
/* ------------------------------------------------------------------------- */

enum { DLG_FILE, DLG_DIR, DLG_LOAD };
static const xbf_font *ui_font;
static int ui_scale;

static void open_dialog(int kind)
{
    int pfd[2];
    char filter[300];
    pid_t parent = getpid();
    if (dlg_pid) { msg(0, "The file dialog is open already"); return; }
    if (pipe(pfd)) return;
    if (kind == DLG_FILE) snprintf(filter, sizeof filter, "%s,.m3u,.m3u8", cfg.extensions);
    else copy(filter, sizeof filter, ".m3u,.m3u8");
    dlg_pid = fork();
    if (dlg_pid < 0) { dlg_pid = 0; close(pfd[0]); close(pfd[1]); return; }
    if (!dlg_pid) {
        char *r;
        close(pfd[0]);
        close(ConnectionNumber(dpy));       /* the dialog makes its own */
        if (player_fd >= 0) close(player_fd);
        if (player_in >= 0) close(player_in);
#ifdef PR_SET_PDEATHSIG
        prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
        if (getppid() != parent) _exit(1);  /* we died before prctl() took */
        signal(SIGTERM, SIG_DFL);
        x11_filechooser_font(ui_font, ui_scale);
        r = x11_filechooser(last_dir[0] ? last_dir : NULL,
                            kind == DLG_DIR ? XP_NAME " - add folder" : kind == DLG_LOAD ? XP_NAME " - load playlist" : XP_NAME " - add video",
                            kind == DLG_DIR ? "Choose a folder to add (with its subfolders)" :
                            kind == DLG_LOAD ? "Choose a playlist to add" : "Choose a video to add",
                            kind == DLG_DIR ? NULL : filter, kind == DLG_DIR ? FC_MODE_DIR : FC_MODE_FILE, NULL);
        if (r && write(pfd[1], r, strlen(r)) < 0) _exit(1);
        _exit(0);
    }
    close(pfd[1]);
    dlg_fd = pfd[0];
    fcntl(dlg_fd, F_SETFD, FD_CLOEXEC);
    dlg_kind = kind;
    dlg_n = 0;
}

static void read_dialog(void)
{
    ssize_t r = read(dlg_fd, dlg_buf + dlg_n, sizeof dlg_buf - 1 - (size_t)dlg_n);
    int before = ntr, added;
    char *slash;
    if (r > 0) { dlg_n += (int)r; return; }
    if (r < 0 && errno == EINTR) return;
    close(dlg_fd);
    dlg_fd = -1;
    if (!dlg_n) return;
    dlg_buf[dlg_n] = '\0';
    copy(last_dir, sizeof last_dir, dlg_buf);
    if (dlg_kind != DLG_DIR && (slash = strrchr(last_dir, '/'))) *slash = '\0';
    if (dlg_kind == DLG_DIR) {
        /* keep the folder above, so the next dialog shows its neighbours */
        if ((slash = strrchr(last_dir, '/')) && slash != last_dir) *slash = '\0';
    }
    scan_next = 0;
    added = add_path(dlg_buf, 1, 0);
    msg(0, "Added %d video%s from %s", added, added == 1 ? "" : "s", base_name(dlg_buf));
    if (added && !player && before == 0) play(0, 1);
}

/* ------------------------------------------------------------------------- */
/* XDND (drop target side, protocol version 5) - from xpmdnd                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    Atom XdndAware, XdndEnter, XdndPosition, XdndStatus, XdndLeave, XdndDrop,
         XdndFinished, XdndSelection, XdndActionCopy, XdndTypeList,
         uri_list, dnd_prop;
    Window source;      /* the drag source window, from XdndEnter */
    int    version;
    int    active;      /* a drag is over the window */
    int    acceptable;  /* source offers text/uri-list */
    int    waiting;     /* drop happened, waiting for SelectionNotify */
    int    told;        /* the picture says what a drop does */
    int    x, y;        /* last pointer position, window coordinates */
} Dnd;
static Dnd dnd;

static void dnd_init(void)
{
    Atom version = 5;
    dnd.XdndAware      = XInternAtom(dpy, "XdndAware", False);
    dnd.XdndEnter      = XInternAtom(dpy, "XdndEnter", False);
    dnd.XdndPosition   = XInternAtom(dpy, "XdndPosition", False);
    dnd.XdndStatus     = XInternAtom(dpy, "XdndStatus", False);
    dnd.XdndLeave      = XInternAtom(dpy, "XdndLeave", False);
    dnd.XdndDrop       = XInternAtom(dpy, "XdndDrop", False);
    dnd.XdndFinished   = XInternAtom(dpy, "XdndFinished", False);
    dnd.XdndSelection  = XInternAtom(dpy, "XdndSelection", False);
    dnd.XdndActionCopy = XInternAtom(dpy, "XdndActionCopy", False);
    dnd.XdndTypeList   = XInternAtom(dpy, "XdndTypeList", False);
    dnd.uri_list       = XInternAtom(dpy, "text/uri-list", False);
    dnd.dnd_prop       = XInternAtom(dpy, "XDND_DATA", False);
    XChangeProperty(dpy, win, dnd.XdndAware, XA_ATOM, 32, PropModeReplace, (unsigned char *)&version, 1);
}

static void dnd_send(Atom type, long l1, long l2, long l3, long l4)
{
    XEvent ev;
    if (dnd.source == None) return;
    memset(&ev, 0, sizeof ev);
    ev.xclient.type         = ClientMessage;
    ev.xclient.display      = dpy;
    ev.xclient.window       = dnd.source;          /* the SOURCE, not our window */
    ev.xclient.message_type = type;
    ev.xclient.format       = 32;
    ev.xclient.data.l[0]    = (long)win;
    ev.xclient.data.l[1]    = l1;
    ev.xclient.data.l[2]    = l2;
    ev.xclient.data.l[3]    = l3;
    ev.xclient.data.l[4]    = l4;
    XSendEvent(dpy, dnd.source, False, NoEventMask, &ev);
    XFlush(dpy);
}

/* Every drop must end with exactly one XdndFinished, accepted or not -
 * otherwise the file manager keeps its drag icon on screen. */
static void dnd_finish(int accepted)
{
    dnd_send(dnd.XdndFinished, accepted ? 1 : 0, accepted ? (long)dnd.XdndActionCopy : (long)None, 0, 0);
    dnd.source = None;
    dnd.active = dnd.waiting = dnd.acceptable = 0;
    need_draw = 1;
}

static void dnd_enter(const XClientMessageEvent *m)
{
    dnd.source     = (Window)m->data.l[0];
    dnd.version    = (int)((unsigned long)m->data.l[1] >> 24);
    dnd.active     = 1;
    dnd.waiting    = 0;
    dnd.acceptable = dnd.told = 0;
    if (m->data.l[1] & 1) {                  /* more than 3 types: read XdndTypeList */
        Atom type; int fmt; unsigned long n = 0, after, i; unsigned char *data = NULL;
        if (XGetWindowProperty(dpy, dnd.source, dnd.XdndTypeList, 0, 1024, False, XA_ATOM,
                               &type, &fmt, &n, &after, &data) == Success && data) {
            Atom *t = (Atom *)(void *)data;
            for (i = 0; i < n; i++) if (t[i] == dnd.uri_list) dnd.acceptable = 1;
            XFree(data);
        }
    } else {
        int i;
        for (i = 2; i <= 4; i++) if ((Atom)m->data.l[i] == dnd.uri_list) dnd.acceptable = 1;
    }
}

static int in_picture(int x, int y);
static int drop_row(int y);

static void dnd_position(const XClientMessageEvent *m)
{
    int rx = (int)(((unsigned long)m->data.l[2] >> 16) & 0xFFFF), ry = (int)(m->data.l[2] & 0xFFFF);
    int wx = 0, wy = 0;
    Window child;
    if ((Window)m->data.l[0] != dnd.source) {   /* position without enter: be tolerant */
        dnd.source = (Window)m->data.l[0];
        dnd.active = 1;
    }
    XTranslateCoordinates(dpy, RootWindow(dpy, scr), win, rx, ry, &wx, &wy, &child);
    if (wx != dnd.x || wy != dnd.y) {
        need_draw = 1;
        if (dnd.acceptable && in_picture(wx, wy) && !dnd.told) { cmd("osd Drop to play"); dnd.told = 1; }
    }
    dnd.x = wx;
    dnd.y = wy;
    /* bit0 = accept; empty rectangle => keep sending positions */
    dnd_send(dnd.XdndStatus, dnd.acceptable ? 1 : 0, 0, 0, dnd.acceptable ? (long)dnd.XdndActionCopy : (long)None);
}

static void dnd_drop(const XClientMessageEvent *m)
{
    Time t;
    if ((Window)m->data.l[0] != dnd.source) dnd.source = (Window)m->data.l[0];
    if (!dnd.acceptable) { dnd_finish(0); msg(1, "Drop refused: no file list offered"); return; }
    t = dnd.version >= 1 ? (Time)m->data.l[2] : CurrentTime;
    dnd.waiting = 1;
    XConvertSelection(dpy, dnd.XdndSelection, dnd.uri_list, dnd.dnd_prop, win, t);
}

/* On the picture: plays at once, after the video playing in the list. On
   the playlist: goes in where it is dropped. */
static void dnd_selection(const XSelectionEvent *se)
{
    int added = 0, tried = 0, before = ntr, at, now_play = in_picture(dnd.x, dnd.y);
    if (!dnd.waiting) return;
    at = !now_play ? drop_row(dnd.y) : cur >= 0 ? cur + 1 : next_after;
    if (at > ntr) at = ntr;
    scan_next = 0;
    if (se->property != None) {
        Atom type; int fmt; unsigned long n = 0, after; unsigned char *data = NULL;
        if (XGetWindowProperty(dpy, win, se->property, 0, 1L << 22, True, AnyPropertyType,
                               &type, &fmt, &n, &after, &data) == Success && data) {
            char *save = NULL, *line;
            for (line = strtok_r((char *)data, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
                const char *p;
                char *path;
                if (*line == '#') continue;                     /* uri-list comment */
                if (strncmp(line, "file:", 5) != 0) { msg(1, "Skipped non-local URI %s", line); continue; }
                p = line + 5;
                if (p[0] == '/' && p[1] == '/') {               /* file://host/path */
                    p += 2;
                    while (*p && *p != '/') p++;
                }
                if (!(path = uri_decode(p))) continue;
                tried++;
                added += add_path(path, 1, 0);
                free(path);
            }
            XFree(data);
        }
    }
    if (added && at < before) rotate_in(before, at);
    if (added) msg(0, "Added %d video%s", added, added == 1 ? "" : "s");
    else if (!tried) msg(1, "Drop contained no local files");
    else msg(1, "No videos in the drop");
    if (added && (now_play || (!player && before == 0))) play(at < before ? at : before, 1);
    dnd_finish(added > 0);
}

static int x_error(Display *d, XErrorEvent *e)
{
    /* e.g. BadWindow when a drag source vanished - not fatal for us */
    char m[128];
    XGetErrorText(d, e->error_code, m, sizeof m);
    fprintf(stderr, XP_NAME ": X error ignored: %s (request %d)\n", m, e->request_code);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Layout and drawing                                                        */
/* ------------------------------------------------------------------------- */

enum { B_PREV, B_PLAY, B_STOP, B_NEXT, B_MUTE, B_SUBS, B_ASPECT, B_SHUF, B_REP,
       B_LIST, B_FULL,
       B_ADD, B_DIR, B_LOAD, B_SAVE, B_DEL, B_CLR, NB };
static const char *const tip[NB] = {
    "Back: start of the video, or the one before (b)", "Play / pause (Space)", "Stop (t)", "Next video (n)",
    "Mute on/off (m)", "Subtitles on/off (s); z / x: earlier / later", "Aspect: auto, 4:3, 16:9 (a)",
    "Shuffle on/off (u)", "Repeat: off / all / one (r)",
    "Playlist on/off (l)", "Fullscreen, with tinyvid's keys (f, or double-click the picture)",
    "Add videos (Ctrl+O)", "Add a folder with its subfolders (Ctrl+D)", "Add a playlist, .m3u (Ctrl+L)",
    "Save the playlist as .m3u (Ctrl+S)", "Remove the selected video (Delete)",
    "Clear the playlist (Shift+Delete)" };
static const char *const btn_text[NB] = { NULL, NULL, NULL, NULL, NULL, "Subs", "Aspect", "Shuffle", NULL,
    "Playlist", "Fullscreen", "Add", "Folder", "Load", "Save", "Remove", "Clear" };
static const char *const rep_label[3] = { "No repeat", "Repeat all", "Repeat one" };
static struct { int x, y, w, h; } bt[NB];
static int U, A, PAD;                   /* line height, ascent, padding */
static int vid_w, vid_h;                /* the picture's window, at 0,0 */
static int list_x, list_y, list_w, list_h, row_h, rows, sb_w;
static int panel_y, status_y, status_h;
static int prog_x, prog_y, prog_w, prog_h, vol_x, vol_w;
static int hover = -1, hover_row = -1, hover_bar, hover_x, sb_drag, vol_drag;
static int seek_drag, seek_track;       /* time bar: dragging */
static int mb_active;                   /* minibuffer: "Save playlist as" */
static char mb[PATH_MAX];
static long long last_click;
static int last_click_row = -1;
static long long click_at;              /* a click on the picture, unless a 2nd follows */
static int click_x, click_y;
static long long last_motion;           /* over the picture */
static int over_picture, pointer_hidden;

static void layout(void)
{
    static int ow, oh;
    int x, xr, b, bh = U + PAD, iw = bh * 4 / 3, gap = PAD / 2, w;

    status_h = U + PAD;
    status_y = win_h - status_h;
    prog_h = U / 2 > 4 ? U / 2 : 4;
    panel_y = status_y - (PAD + U + PAD / 2 + U + PAD / 2 + bh + PAD);
    list_w = show_list ? cfg.list_width * U / 13 : 0;
    if (list_w > win_w / 2) list_w = win_w / 2;
    vid_w = fs ? win_w : win_w - list_w - (list_w > 0);
    vid_h = fs ? win_h : panel_y;
    if (vid_h < 1) vid_h = 1;
    if (vid_w != ow || vid_h != oh) {
        XResizeWindow(dpy, vwin, (unsigned)vid_w, (unsigned)vid_h);
        XResizeWindow(dpy, shield, (unsigned)vid_w, (unsigned)vid_h);
        ow = vid_w;
        oh = vid_h;
    }

    memset(bt, 0, sizeof bt);
    /* time bar */
    prog_y = panel_y + PAD + U + PAD / 2 + (U - prog_h) / 2;
    prog_x = PAD + xbf_text_width(tx, dur_ms >= 3600000 ? "0:00:00" : "00:00") + PAD;
    prog_w = win_w - 2 * prog_x;
    if (prog_w < 20) prog_w = 20;

    /* buttons below it: from the right the window's, from the left the rest,
       as far as they fit */
    xr = win_w - PAD;
    for (b = B_FULL; b >= B_LIST; b--) {
        w = xbf_text_width(tx, btn_text[b]) + 2 * PAD;
        xr -= w;
        bt[b].x = xr; bt[b].w = w;
        xr -= gap;
    }
    x = PAD;
    vol_w = 0;
    for (b = 0; b < B_LIST; b++) {
        w = b == B_REP ? xbf_text_width(tx, rep_label[1]) + 2 * PAD :
            btn_text[b] ? xbf_text_width(tx, btn_text[b]) + 2 * PAD : iw;
        if (b == B_MUTE || b == B_SHUF) x += PAD;           /* groups */
        if (x + w > xr) break;
        bt[b].x = x; bt[b].w = w;
        x += w + gap;
        if (b == B_MUTE) {
            int tw = xbf_text_width(tx, "100%") + PAD;
            vol_x = x + PAD / 2;
            vol_w = 6 * U;
            if (x + vol_w + tw + PAD > xr) { vol_w = 0; continue; }
            x += vol_w + tw + 2 * PAD;
        }
    }
    for (b = 0; b <= B_FULL; b++) { bt[b].y = status_y - PAD - bh; bt[b].h = bh; }

    /* playlist: two rows of buttons under the list */
    list_x = win_w - list_w;
    list_y = 0;
    row_h = U + 2;
    list_h = panel_y - 2 * bh - gap - 2 * PAD;
    if (list_h < 0 || !list_w) list_h = 0;
    rows = list_h / row_h;
    sb_w = U / 2 > 6 ? U / 2 : 6;
    if (list_w) {
        w = (list_w - 2 * PAD - 2 * gap) / 3;
        for (b = B_ADD; b < NB; b++) {
            int k = b - B_ADD;
            bt[b].x = list_x + PAD + k % 3 * (w + gap);
            bt[b].y = list_h + PAD + k / 3 * (bh + gap);
            bt[b].w = k % 3 == 2 ? win_w - PAD - bt[b].x : w;
            bt[b].h = bh;
        }
    }
    if (top > ntr - rows) top = ntr - rows;
    if (top < 0) top = 0;
}

static void ensure_visible(int i)
{
    if (i < top) top = i;
    if (rows > 0 && i >= top + rows) top = i - rows + 1;
    if (top < 0) top = 0;
}

static void fill(int c, int x, int y, int w, int h)
{
    XSetForeground(dpy, gc, col[c]);
    XFillRectangle(dpy, back, gc, x, y, (unsigned)(w > 0 ? w : 0), (unsigned)(h > 0 ? h : 0));
}

static void frame(int c, int x, int y, int w, int h)
{
    XSetForeground(dpy, gc, col[c]);
    XDrawRectangle(dpy, back, gc, x, y, (unsigned)(w - 1), (unsigned)(h - 1));
}

static void fmt_time(char *o, size_t n, long ms)
{
    long s = ms / 1000;
    if (s >= 3600) snprintf(o, n, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(o, n, "%ld:%02ld", s / 60, s % 60);
}

static void text(int c, int x, int y, const char *s, int w)     /* y: top of the line */
{
    if (w > 0) xbf_draw_fit(tx, back, x, y + A, col[c], s, w, XBF_CUT_END);
}

static void poly(Drawable d, XPoint *p, int n)
{
    XFillPolygon(dpy, d, gc, p, n, Nonconvex, CoordModeOrigin);
}

static void tri(Drawable d, int x0, int x1, int cy, int s)      /* pointing from x0 to x1 */
{
    XPoint p[3];
    p[0].x = p[1].x = (short)x0; p[2].x = (short)x1;
    p[0].y = (short)(cy - s / 2); p[1].y = (short)(cy + s / 2); p[2].y = (short)cy;
    poly(d, p, 3);
}

/* Media symbols, drawn to the button's size; sym: B_* or S_PAUSE */
#define S_PAUSE NB
static void icon(int sym, int x, int y, int w, int h, int c)
{
    int s = (h < w ? h : w) / 2, cx = x + w / 2, cy = y + h / 2;
    XSetForeground(dpy, gc, col[c]);
    switch (sym) {
    case B_PLAY: tri(back, cx - s / 2, cx + s / 2, cy, s); break;
    case S_PAUSE:
        XFillRectangle(dpy, back, gc, cx - s / 2, cy - s / 2, (unsigned)(s / 3), (unsigned)s);
        XFillRectangle(dpy, back, gc, cx + s / 2 - s / 3, cy - s / 2, (unsigned)(s / 3), (unsigned)s);
        break;
    case B_STOP:
        s = s * 4 / 5;
        XFillRectangle(dpy, back, gc, cx - s / 2, cy - s / 2, (unsigned)s, (unsigned)s);
        break;
    case B_PREV: case B_NEXT: {
        int d = sym == B_NEXT ? 1 : -1, bar = s / 6 > 2 ? s / 6 : 2;
        XFillRectangle(dpy, back, gc, d > 0 ? cx + s / 2 - bar : cx - s / 2, cy - s / 2, (unsigned)bar, (unsigned)s);
        tri(back, cx - d * s / 2, cx + d * (s / 2 - bar), cy, s);
        break;
    }
    case B_MUTE: {
        XPoint p[6];
        int x0 = cx - s * 3 / 4, i;
        s = s * 5 / 4;
        for (i = 0; i < 6; i++) {
            static const signed char px[6] = { 0, 1, 2, 2, 1, 0 }, py[6] = { -2, -2, -5, 5, 2, 2 };
            p[i].x = (short)(x0 + px[i] * s / 4);
            p[i].y = (short)(cy + py[i] * s / 10);
        }
        poly(back, p, 6);
        x0 += s * 3 / 4;
        if (muted) {
            XDrawLine(dpy, back, gc, x0, cy - s / 5, x0 + s * 2 / 5, cy + s / 5);
            XDrawLine(dpy, back, gc, x0, cy + s / 5, x0 + s * 2 / 5, cy - s / 5);
        } else {
            for (i = 0; i < 2; i++)
                XDrawArc(dpy, back, gc, x0 - s / 4 - i * s / 5, cy - s / 4 - i * s / 5, (unsigned)(s / 2 + i * s * 2 / 5),
                         (unsigned)(s / 2 + i * s * 2 / 5), -45 * 64, 90 * 64);
        }
        break;
    }
    }
}

static const char *const help_lines[] = {
    "space, p      play / pause",
    ".             next picture",
    "left right    10 s back / on; or click or drag the time bar",
    "+ -  m        louder / softer / mute",
    "s  z x        subtitles; earlier / later",
    "a  d  o       aspect, deinterlacing, time on the picture",
    "h             tinyvid's own help, on the picture",
    "f, dbl-click  fullscreen, with tinyvid's keys and clicks",
    "n b  t        next / back / stop",
    "u  r          shuffle, repeat off / all / one",
    "",
    "l             playlist on / off (off: up, down, pgup, pgdn,",
    "              home jump in the video, as in fullscreen)",
    "up/down enter select and play; j: the video playing",
    "sh+up/down    move the selected video",
    "del, sh+del   remove it / clear the playlist",
    "ctrl+O D L S  add videos / a folder / a playlist, save it",
    "q             quit (the playlist is kept)",
    "",
    "Drop files on the picture to play them at once, or into the",
    "playlist. Settings: " XP_NAME " -d > ~/.config/tinyvidx/tinyvidxrc",
};
#define NHELP (int)(sizeof help_lines / sizeof *help_lines)

static void draw_help(void)
{
    int i;
    for (i = 0; i < NHELP; i++)
        xbf_draw(tx, hwin, 2 * PAD, 2 * PAD + i * row_h + A, col[C_FG], help_lines[i]);
}

static void toggle_help(void)
{
    int w = 0, h, i;
    if (hwin) { XDestroyWindow(dpy, hwin); hwin = None; return; }
    for (i = 0; i < NHELP; i++) {
        int k = xbf_text_width(tx, help_lines[i]);
        if (k > w) w = k;
    }
    w += 4 * PAD;
    h = NHELP * row_h + 4 * PAD;
    hwin = XCreateSimpleWindow(dpy, win, (win_w - w) / 2, (win_h - h) / 2, (unsigned)w, (unsigned)h, 1,
                               col[C_ACCENT], col[C_PANEL_BG]);
    XSelectInput(dpy, hwin, ExposureMask | ButtonPressMask);
    XMapRaised(dpy, hwin);
}

/* The picture's window while nothing plays: where to drop */
static void draw_idle(void)
{
    const char *l1 = ntr ? "Stopped" : "Drop videos or folders here",
               *l2 = ntr ? "Click or Space plays" : "or click to add some";
    int hot = dnd.active && dnd.acceptable, c = hot ? C_ACCENT : C_BORDER, m = 2 * U, cy = vid_h / 2, s = 4 * U;
    if (player) return;
    XClearWindow(dpy, vwin);
    if (vid_h < 8 * U) { s = 0; m = PAD; }
    XSetForeground(dpy, gc, col[c]);
    if (!ntr || hot) {
        XSetLineAttributes(dpy, gc, 2, LineOnOffDash, CapButt, JoinMiter);
        if (vid_w > 2 * m && vid_h > 2 * m)
            XDrawRectangle(dpy, vwin, gc, m, m, (unsigned)(vid_w - 2 * m), (unsigned)(vid_h - 2 * m));
        XSetLineAttributes(dpy, gc, 0, LineSolid, CapButt, JoinMiter);
    }
    if (s) tri(vwin, vid_w / 2 - s * 3 / 8, vid_w / 2 + s / 2, cy - s / 2, s);
    if (hot) { l1 = "Drop to play"; l2 = ""; }
    cy += s / 4;
    m = vid_w - 2 * PAD;
    xbf_draw_fit(tx, vwin, (vid_w - xbf_fit_width(tx, l1, m)) / 2, cy + A, col[C_FG], l1, m, XBF_CUT_END);
    xbf_draw_fit(tx, vwin, (vid_w - xbf_fit_width(tx, l2, m)) / 2, cy + row_h + A, col[C_DIM], l2, m, XBF_CUT_END);
}

static void draw_list(void)
{
    int i, digits = 1, nw, tx0, y, sb = ntr > rows, r = list_w - (sb ? sb_w : 0), cw = xbf_char_width(tx);
    char num[16];
    fill(C_BORDER, list_x - 1, 0, 1, panel_y);
    fill(C_BG, list_x, 0, list_w, list_h);
    fill(C_PANEL_BG, list_x, list_h, list_w, panel_y - list_h);
    if (!ntr) text(C_DIM, list_x + PAD, PAD / 2, "The playlist is empty", list_w - 2 * PAD);
    for (i = ntr; i >= 10; i /= 10) digits++;
    nw = digits * cw;
    if (nw < row_h) nw = row_h;
    tx0 = PAD + nw + cw;
    for (i = 0; i < rows && top + i < ntr; i++) {
        int t = top + i, c = C_FG;
        y = i * row_h;
        if (t == sel) { fill(C_SEL_BG, list_x, y, r, row_h); c = C_SEL_FG; }
        if (t == cur) {
            icon(!player ? B_STOP : paused ? S_PAUSE : B_PLAY, list_x + PAD + nw - row_h, y, row_h, row_h, C_ACCENT);
            if (t != sel) c = C_ACCENT;
        } else {
            snprintf(num, sizeof num, "%d", t + 1);
            xbf_draw(tx, back, list_x + PAD + nw - xbf_text_width(tx, num), y + A + 1, col[t == sel ? C_SEL_FG : C_DIM], num);
        }
        xbf_draw_fit_n(tx, back, list_x + tx0, y + A + 1, col[c], tr[t].path + tr[t].name_off, tr[t].name_len,
                       r - tx0 - PAD / 2, XBF_CUT_MIDDLE);
    }
    if (sb && rows > 0) {
        int th = list_h * rows / ntr, ty;
        if (th < U) th = U;
        ty = (list_h - th) * top / (ntr - rows);
        fill(C_PANEL_BG, win_w - sb_w, 0, sb_w, list_h);
        fill(sb_drag ? C_ACCENT : C_BTN_HOVER, win_w - sb_w + 1, ty, sb_w - 2, th);
    }
    if (dnd.active && dnd.acceptable && dnd.x >= list_x && dnd.y < panel_y) {   /* where a drop goes */
        int k = drop_row(dnd.y) - top;
        if (k >= 0 && k <= rows) fill(C_ACCENT, list_x, k ? k * row_h - 1 : 0, list_w, 2);
    }
}

static void draw_status(void)
{
    char b[100];
    const char *t;
    int c = C_STATUS_FG, y = status_y + PAD / 2, cut = XBF_CUT_END;
    fill(C_STATUS_BG, 0, status_y, win_w, status_h);
    fill(C_BORDER, 0, status_y, win_w, 1);
    if (mb_active) {
        int pw = PAD + xbf_draw(tx, back, PAD, y + A, col[C_ACCENT], "Save playlist as: ");
        pw += xbf_draw_fit(tx, back, pw, y + A, col[C_SEL_FG], mb, win_w - 2 * PAD - pw - xbf_char_width(tx), XBF_CUT_START);
        fill(C_SEL_FG, pw + 1, y, xbf_char_width(tx), U);      /* cursor */
        return;
    }
    if (dnd.active && dnd.acceptable)
        t = in_picture(dnd.x, dnd.y) ? "Drop here: plays at once" : "Drop here: added to the playlist";
    else if (msg_until > now_ms()) { t = msg_text; c = msg_err ? C_ERROR : C_STATUS_FG; }
    else if (hover >= 0) t = tip[hover];
    else if (hover_bar && player) t = dur_ms ? "Click or drag to jump" : "The length of this video is not known";
    else if (hover_row >= 0 && hover_row < ntr) { t = tr[hover_row].path; cut = XBF_CUT_MIDDLE; }
    else {
        snprintf(b, sizeof b, "%d video%s%s%s" DOT "? for keys", ntr, ntr == 1 ? "" : "s", cfg.shuffle ? DOT "shuffle" : "",
                 cfg.repeat == REP_ALL ? DOT "repeat all" : cfg.repeat ? DOT "repeat one" : "");
        t = b;
        c = C_DIM;
    }
    xbf_draw_fit(tx, back, PAD, y + A, col[c], t, win_w - 2 * PAD, cut);
}

static long bar_ms(int x)
{
    return (long)((long long)clampi(x - prog_x, 0, prog_w) * dur_ms / prog_w);
}

static void draw(void)
{
    char a[24];
    int b, y, w = 0, x, has;
    long el = seek_drag ? bar_ms(hover_x) : pos_ms;

    need_draw = 0;
    layout();
    if (!player) draw_idle();
    if (fs) { XFlush(dpy); return; }        /* the picture is all there is */
    if (back_w != win_w || back_h != win_h) {
        if (back) XFreePixmap(dpy, back);
        back = XCreatePixmap(dpy, win, (unsigned)win_w, (unsigned)win_h, (unsigned)DefaultDepth(dpy, scr));
        back_w = win_w;
        back_h = win_h;
    }
    fill(C_PANEL_BG, 0, panel_y, win_w, status_y - panel_y);

    /* name (bold: drawn twice, a pixel apart) and what tinyvid says of the file */
    y = panel_y + PAD;
    has = cur >= 0 && player;
    if (has) {
        if (vinfo[0]) {
            w = xbf_text_width(tx, vinfo);
            if (w > win_w * 3 / 5) w = win_w * 3 / 5;
            text(C_DIM, win_w - PAD - w, y, vinfo, w);
        }
        for (b = 0; b < 2; b++)
            xbf_draw_fit_n(tx, back, PAD + b, y + A, col[C_PANEL_FG], tr[cur].path + tr[cur].name_off, tr[cur].name_len,
                           win_w - 4 * PAD - w, XBF_CUT_MIDDLE);
    } else text(C_DIM, PAD, y, ntr ? "Stopped" : XP_NAME " " XP_VERSION, win_w - 2 * PAD);

    /* time bar, and the time under the pointer */
    y = prog_y - (U - prog_h) / 2;
    fmt_time(a, sizeof a, el);
    text(seek_drag ? C_ACCENT : C_FG, prog_x - PAD - xbf_text_width(tx, a), y, a, win_w);
    if (has && dur_ms) fmt_time(a, sizeof a, dur_ms); else copy(a, sizeof a, "--:--");
    text(C_DIM, prog_x + prog_w + PAD, y, a, win_w);
    fill(C_BTN_BG, prog_x, prog_y, prog_w, prog_h);
    if (has && dur_ms) fill(C_ACCENT, prog_x, prog_y, (int)((long long)prog_w * (el < dur_ms ? el : dur_ms) / dur_ms), prog_h);
    b = has && dur_ms && (seek_drag || hover_bar);
    frame(b ? C_ACCENT : C_BORDER, prog_x, prog_y, prog_w, prog_h);
    if (b) {
        fmt_time(a, sizeof a, bar_ms(hover_x));
        w = xbf_text_width(tx, a) + PAD;
        x = clampi(hover_x, prog_x, prog_x + prog_w);
        fill(C_PANEL_FG, x, prog_y, 1, prog_h);
        x = clampi(x - w / 2, 0, win_w - w);
        fill(C_BTN_ON, x, y - U - PAD / 2, w, U + 2);
        text(C_PANEL_FG, x + PAD / 2, y - U - PAD / 2 + 1, a, w);
    }

    if (list_w) draw_list();
    fill(C_BORDER, 0, panel_y, win_w, 1);

    /* buttons, volume */
    for (b = 0; b < NB; b++) {
        int on = (b == B_SHUF && cfg.shuffle) || (b == B_REP && cfg.repeat) || (b == B_MUTE && muted) ||
                 (b == B_LIST && show_list);
        const char *t = b == B_REP ? rep_label[cfg.repeat] : btn_text[b];
        if (!bt[b].w) continue;
        fill(on ? C_BTN_ON : b == hover ? C_BTN_HOVER : C_BTN_BG, bt[b].x, bt[b].y, bt[b].w, bt[b].h);
        frame(C_BORDER, bt[b].x, bt[b].y, bt[b].w, bt[b].h);
        if (t) {
            w = xbf_text_width(tx, t);
            text(C_BTN_FG, bt[b].x + (bt[b].w > w ? (bt[b].w - w) / 2 : 1), bt[b].y + (bt[b].h - U) / 2, t, bt[b].w - 2);
        } else icon(b == B_PLAY && player && !paused ? S_PAUSE : b, bt[b].x, bt[b].y, bt[b].w, bt[b].h, C_BTN_FG);
    }
    if (vol_w) {
        y = bt[B_MUTE].y + (bt[B_MUTE].h - prog_h) / 2;
        fill(C_BTN_BG, vol_x, y, vol_w, prog_h);
        fill(muted ? C_DIM : C_ACCENT, vol_x, y, vol_w * volume / 100, prog_h);
        frame(vol_drag ? C_ACCENT : C_BORDER, vol_x, y, vol_w, prog_h);
        snprintf(a, sizeof a, "%d%%", volume);
        text(C_DIM, vol_x + vol_w + PAD, bt[B_MUTE].y + (bt[B_MUTE].h - U) / 2, a, win_w);
    }
    draw_status();
    XCopyArea(dpy, back, win, gc, 0, 0, (unsigned)win_w, (unsigned)win_h, 0, 0);
    XFlush(dpy);
}

/* A long scan (a big folder dropped) shows how far it has come, every
   quarter second; X events wait until it is done. */
static void scan_progress(void)
{
    static unsigned count;
    long long t;
    if (!win || ++count & 255) return;      /* the clock every 256 entries */
    t = now_ms();
    if (!scan_next) { scan_next = t + 250; return; }
    if (t < scan_next) return;
    scan_next = t + 250;
    msg(0, "Adding\xE2\x80\xA6 %d videos", ntr);
    draw();
}

static int list_row(int x, int y)   /* playlist index under x, y, or -1 */
{
    int r;
    if (!list_w || x < list_x || y < 0 || y >= rows * row_h) return -1;
    r = top + y / row_h;
    return r < ntr ? r : -1;
}

static int drop_row(int y)          /* insert position for a drop at y */
{
    int r = top + (y + row_h / 2) / row_h;
    return !list_w || y >= panel_y || r > ntr ? ntr : r;
}

static int in_picture(int x, int y) { return x < vid_w && y < vid_h; }

static int button_at(int x, int y)
{
    int b;
    for (b = 0; b < NB; b++)
        if (x >= bt[b].x && x < bt[b].x + bt[b].w && y >= bt[b].y && y < bt[b].y + bt[b].h) return b;
    return -1;
}

/* ------------------------------------------------------------------------- */
/* Fullscreen                                                                */
/* ------------------------------------------------------------------------- */

static int has_atom(Window w, Atom prop, Atom a)    /* is a in the list prop? */
{
    Atom type;
    int fmt, on = 0;
    unsigned long n, after, i;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, w, prop, 0, 4096, False, XA_ATOM, &type, &fmt, &n, &after, &data) == Success &&
        data && type == XA_ATOM && fmt == 32)
        for (i = 0; i < n; i++) on |= ((Atom *)(void *)data)[i] == a;
    if (data) XFree(data);
    return on;
}

static void now_fullscreen(int on)
{
    if (fs == on) return;
    fs = on;
    if (hwin) toggle_help();
    if (!on && help_on) { cmd("key h"); help_on = 0; }
    hover = hover_row = -1;
    hover_bar = 0;
    last_motion = now_ms();
    need_draw = 1;
}

static void set_fullscreen(int on)
{
    if (fs == on) return;
    if (ewmh_fs) {                  /* asked for; done when the property says so */
        XEvent e;
        memset(&e, 0, sizeof e);
        e.xclient.type = ClientMessage;
        e.xclient.window = win;
        e.xclient.message_type = a_net_wm_state;
        e.xclient.format = 32;
        e.xclient.data.l[0] = on;   /* _NET_WM_STATE_ADD / REMOVE */
        e.xclient.data.l[1] = (long)a_net_fullscreen;
        e.xclient.data.l[3] = 1;
        XSendEvent(dpy, RootWindow(dpy, scr), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
        return;
    }
    if (on) {                       /* no such window manager: cover the screen */
        Window child;
        XTranslateCoordinates(dpy, win, RootWindow(dpy, scr), 0, 0, &save_x, &save_y, &child);
        save_w = win_w;
        save_h = win_h;
        XMoveResizeWindow(dpy, win, 0, 0, (unsigned)DisplayWidth(dpy, scr), (unsigned)DisplayHeight(dpy, scr));
        XRaiseWindow(dpy, win);
    } else {
        XMoveResizeWindow(dpy, win, save_x, save_y, (unsigned)save_w, (unsigned)save_h);
    }
    now_fullscreen(on);
}

/* ------------------------------------------------------------------------- */
/* Input                                                                     */
/* ------------------------------------------------------------------------- */

static void start_save(void)
{
    const char *h = getenv("HOME");
    snprintf(mb, sizeof mb, "%s/playlist.m3u", last_dir[0] ? last_dir : h ? h : ".");
    mb_active = 1;
    need_draw = 1;
}

static void quit(void);

static void button(int b)
{
    int i;
    need_draw = 1;
    switch (b) {
    case B_PREV: prev(); break;
    case B_PLAY: pause_toggle(); break;
    case B_STOP: stop(); break;
    case B_NEXT: next(1); break;
    case B_MUTE: mute_toggle(); break;
    case B_SUBS: cmd("key s"); break;
    case B_ASPECT: cmd("key a"); break;
    case B_SHUF:
        cfg.shuffle = !cfg.shuffle;
        for (i = 0; i < ntr; i++) tr[i].played = i == cur;
        msg(0, "Shuffle %s", cfg.shuffle ? "on" : "off");
        break;
    case B_REP: cfg.repeat = (cfg.repeat + 1) % 3; msg(0, "%s", rep_label[cfg.repeat]); break;
    case B_LIST: show_list = !show_list; break;
    case B_FULL:
        if (player || fs) set_fullscreen(!fs);
        else msg(0, "Fullscreen is for a video playing");
        break;
    case B_ADD: open_dialog(DLG_FILE); break;
    case B_DIR: open_dialog(DLG_DIR); break;
    case B_LOAD: open_dialog(DLG_LOAD); break;
    case B_SAVE: if (ntr) start_save(); else msg(1, "The playlist is empty"); break;
    case B_DEL: case B_CLR:
        if (!ntr) break;
        if (player && (b == B_CLR || sel == cur)) stop();
        if (b == B_CLR) { clear_tracks(); msg(0, "Playlist cleared"); }
        else remove_track(sel);
        break;
    }
}

static void key_minibuffer(KeySym ks, const char *buf, int n)
{
    if (ks == XK_Escape) { mb_active = 0; msg(0, "Not saved"); return; }
    if (ks == XK_Return || ks == XK_KP_Enter) {
        char p[PATH_MAX], *s;
        mb_active = 0;
        copy(p, sizeof p, trim(mb));
        expand_home(p, sizeof p);
        if (!*p) return;
        if (!strchr(base_name(p), '.')) strncat(p, ".m3u", sizeof p - strlen(p) - 1);
        if (save_m3u(p, 0)) {
            msg(0, "Saved %d video%s to %s", ntr, ntr == 1 ? "" : "s", p);
            copy(last_dir, sizeof last_dir, p);
            if ((s = strrchr(last_dir, '/'))) *s = '\0';
        }
        return;
    }
    if (ks == XK_BackSpace) {
        size_t l = strlen(mb);
        while (l && (mb[l - 1] & 0xC0) == 0x80) l--;    /* whole UTF-8 character */
        if (l) l--;
        mb[l] = '\0';
        return;
    }
    if (n == 1 && buf[0] == 21) { mb[0] = '\0'; return; }       /* Ctrl+U */
    if (n == 1 && (unsigned char)buf[0] >= 32 && buf[0] != 127) {
        size_t l = strlen(mb);
        l += (size_t)put_utf8(mb + l, (int)(sizeof mb - l), (unsigned char)buf[0]);  /* Latin-1 */
        mb[l] = '\0';
    }
}

/* A key for tinyvid, as if pressed in its window */
static void forward(KeySym ks)
{
    static const struct { unsigned short ks; const char *name; } names[] = {
        { XK_space, "space" }, { XK_Left, "Left" }, { XK_Right, "Right" }, { XK_Up, "Up" }, { XK_Down, "Down" },
        { XK_Page_Up, "Page_Up" }, { XK_Page_Down, "Page_Down" }, { XK_Home, "Home" },
    };
    size_t i;
    if (ks > 32 && ks < 127) { cmd("key %c", (int)ks); return; }
    for (i = 0; i < sizeof names / sizeof *names; i++)
        if (names[i].ks == ks) cmd("key %s", names[i].name);
}

static void select_row(int i)
{
    sel = clampi(i, 0, ntr ? ntr - 1 : 0);
    ensure_visible(sel);
}

static void key(XKeyEvent *k)
{
    char buf[8];
    KeySym ks = NoSymbol;
    int n = XLookupString(k, buf, sizeof buf, &ks, NULL), shift = k->state & ShiftMask;
    int list = show_list && !fs, page = rows > 1 ? rows - 1 : 1;
    need_draw = 1;
    if (mb_active) { key_minibuffer(ks, buf, n); return; }
    if (hwin) { toggle_help(); if (ks == XK_Escape || ks == XK_question || ks == XK_F1) return; }
    if (ks >= XK_A && ks <= XK_Z) ks += XK_a - XK_A;
    if ((k->state & ControlMask) && !fs) {
        if (ks == XK_o) button(B_ADD);
        else if (ks == XK_d) button(B_DIR);
        else if (ks == XK_l) button(B_LOAD);
        else if (ks == XK_s) button(B_SAVE);
        else if (ks == XK_q) quit();
        return;
    }
    switch (ks) {                   /* in the window and in fullscreen */
    case XK_q: quit(); return;
    case XK_f: button(B_FULL); return;
    case XK_n: case 0x1008FF17: button(B_NEXT); return;     /* and the media keys */
    case XK_b: case 0x1008FF16: button(B_PREV); return;
    case XK_space: case XK_p: case 0x1008FF14: button(B_PLAY); return;
    case 0x1008FF31: cmd("pause"); return;
    case 0x1008FF15: button(B_STOP); return;
    case XK_m: case 0x1008FF12: button(B_MUTE); return;
    case XK_plus: case XK_equal: case XK_0: case XK_KP_Add: case 0x1008FF13: set_volume(volume + 5); return;
    case XK_minus: case XK_9: case XK_KP_Subtract: case 0x1008FF11: set_volume(volume - 5); return;
    case XK_Escape:
        if (help_on) { cmd("key h"); help_on = 0; }
        else if (fs) set_fullscreen(0);
        return;
    case XK_h: case XK_F1: case XK_question:
        if (player && (fs || ks == XK_h)) { cmd("key h"); help_on = !help_on; }
        else toggle_help();
        return;
    }
    if (list) switch (ks) {
    case XK_Return: case XK_KP_Enter: if (ntr) play(clampi(sel, 0, ntr - 1), 1); return;
    case XK_Up: case XK_KP_Up: if (shift) { move_track(sel, -1); ensure_visible(sel); } else select_row(sel - 1); return;
    case XK_Down: case XK_KP_Down: if (shift) { move_track(sel, 1); ensure_visible(sel); } else select_row(sel + 1); return;
    case XK_Page_Up: select_row(sel - page); return;
    case XK_Page_Down: select_row(sel + page); return;
    case XK_Home: select_row(0); return;
    case XK_End: select_row(ntr - 1); return;
    case XK_Delete: case XK_KP_Delete: button(shift ? B_CLR : B_DEL); return;
    case XK_j: if (cur >= 0) select_row(cur); return;
    }
    if (!fs) switch (ks) {
    case XK_l: button(B_LIST); return;
    case XK_t: button(B_STOP); return;
    case XK_r: button(B_REP); return;
    case XK_u: button(B_SHUF); return;
    }
    forward(ks);                    /* . a d o s z x, arrows ...: tinyvid's */
}

static void scroll_to(int y)        /* scrollbar drag */
{
    if (ntr <= rows) return;
    top = clampi(y * ntr / (list_h > 0 ? list_h : 1) - rows / 2, 0, ntr - rows);
    need_draw = 1;
}

static int on_bar(int x, int y)     /* the time bar, with some room around it */
{
    int slack = (U - prog_h) / 2 + 2;
    return x >= prog_x - 2 && x <= prog_x + prog_w + 2 && y >= prog_y - slack && y < prog_y + prog_h + slack;
}

static void drag_volume(int x) { set_volume((x - vol_x) * 100 / (vol_w ? vol_w : 1)); }

/* The picture: as tinyvid's own window, but a click pauses (in fullscreen,
   or with click = jump, it jumps, as tinyvid's does) */
static void picture_press(XButtonEvent *e)
{
    long long t = now_ms();
    if (e->button == Button4 || e->button == Button5) {
        if (player) cmd("seek %s10", e->button == Button4 ? "+" : "-");
        return;
    }
    if (e->button != Button1) return;
    if (click_at && t - click_at < 350 && abs(e->x - click_x) < 6 && abs(e->y - click_y) < 6) {
        click_at = 0;
        if (player || fs) set_fullscreen(!fs);
        return;
    }
    click_at = t;
    click_x = e->x;
    click_y = e->y;
}

static void picture_click(void)     /* no second click came */
{
    click_at = 0;
    if (!player) { if (ntr) pause_toggle(); else open_dialog(DLG_FILE); }
    else if (cfg.click_pause && !fs) cmd("toggle");
    else if (dur_ms && vid_w) seek_to((long)((long long)dur_ms * click_x / vid_w));
}

static void press(XButtonEvent *e)
{
    int b, r;
    if (e->window == hwin || hwin) { toggle_help(); return; }
    if (e->window == shield) { picture_press(e); return; }
    if (mb_active || fs) return;
    need_draw = 1;
    if (e->button == Button4 || e->button == Button5) {
        int up = e->button == Button4;
        if (e->y >= panel_y) set_volume(volume + (up ? 5 : -5));
        else top = clampi(top + (up ? -3 : 3), 0, ntr > rows ? ntr - rows : 0);
        return;
    }
    if (e->button != Button1) return;
    if ((b = button_at(e->x, e->y)) >= 0) { button(b); return; }
    if (on_bar(e->x, e->y)) {
        if (player && dur_ms) { seek_drag = 1; seek_track = cur; hover_x = e->x; }
        return;
    }
    if (vol_w && e->x >= vol_x - 2 && e->x <= vol_x + vol_w + 2 && e->y >= bt[B_MUTE].y && e->y < status_y) {
        vol_drag = 1;
        drag_volume(e->x);
        return;
    }
    if (list_w && ntr > rows && e->x >= win_w - sb_w && e->y < list_h) { sb_drag = 1; scroll_to(e->y); return; }
    if ((r = list_row(e->x, e->y)) >= 0) {
        long long t = now_ms();
        sel = r;
        if (r == last_click_row && t - last_click < 400) { play(r, 1); last_click_row = -1; }
        else { last_click = t; last_click_row = r; }
    }
}

static void motion(int x, int y)
{
    int h = button_at(x, y), r = list_row(x, y), hb = on_bar(x, y);
    if (sb_drag) { scroll_to(y); return; }
    if (vol_drag) { drag_volume(x); return; }
    if (h != hover || r != hover_row || hb != hover_bar || ((hb || seek_drag) && x != hover_x)) need_draw = 1;
    hover = h; hover_row = r; hover_bar = hb; hover_x = x;
}

static void release(XButtonEvent *e)
{
    if (seek_drag && cur == seek_track) seek_to(bar_ms(e->x));  /* not if the video changed meanwhile */
    if (seek_drag || sb_drag || vol_drag) need_draw = 1;
    seek_drag = sb_drag = vol_drag = 0;
}

static void hide_pointer(int hide)  /* over the picture */
{
    if (hide == pointer_hidden) return;
    pointer_hidden = hide;
    if (hide) XDefineCursor(dpy, shield, blank);
    else XUndefineCursor(dpy, shield);
}

/* ------------------------------------------------------------------------- */
/* Start, loop, end                                                          */
/* ------------------------------------------------------------------------- */

static void on_signal(int s)
{
    int e = errno;
    if (s != SIGCHLD) got_quit = 1;
    if (write(sig_pipe[1], "x", 1) < 0) { /* nothing to do */ }
    errno = e;
}

static void quit(void)
{
    stop_player();
    if (dlg_pid) kill(dlg_pid, SIGTERM);
    if (cfg.remember) save_m3u(state_path, 1);
    quit_now = 1;
}

static unsigned long alloc_col(const char *s, const char *fallback)
{
    XColor c;
    Colormap cm = DefaultColormap(dpy, scr);
    if (XParseColor(dpy, cm, s, &c) && XAllocColor(dpy, cm, &c)) return c.pixel;
    msg(1, "Colour \"%s\" not understood", s);
    if (XParseColor(dpy, cm, fallback, &c) && XAllocColor(dpy, cm, &c)) return c.pixel;
    return WhitePixel(dpy, scr);
}

/* Window icon: the shapes of desktop/tinyvidx.svg (a 256-unit square),
   drawn at 16, 32 and 48 pixels with 4x4 samples a pixel, in the rc
   colours (panel_bg, border, accent). Keep the two in step. */
static int in_rrect(double x, double y, double lo, double hi, double r)
{
    double cx = x < lo + r ? lo + r : x > hi - r ? hi - r : x;
    double cy = y < lo + r ? lo + r : y > hi - r ? hi - r : y;
    if (x < lo || x > hi || y < lo || y > hi) return 0;
    return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r;
}

static int icon_layer(double x, double y)   /* 0 none, 1 background, 2 rim, 3 film and play sign */
{
    int k;
    if (x >= 96 && x <= 190 && (y > 128 ? y - 128 : 128 - y) <= (190 - x) * 56 / 94) return 3;
    for (k = 0; k < 4; k++)                 /* the film's holes */
        if (y >= 42 + 48 * k && y <= 70 + 48 * k && ((x >= 34 && x <= 58) || (x >= 198 && x <= 222))) return 3;
    if (in_rrect(x, y, 14, 242, 46)) return 1;
    if (in_rrect(x, y, 10, 246, 50)) return 2;
    return 0;
}

static void set_icon(void)
{
    static const int sizes[3] = { 16, 32, 48 };
    unsigned long rgb[4] = { 0, 0x262626, 0x444444, 0x5a9ae0 }, *data, *p;
    int layer_col[4] = { -1, C_PANEL_BG, C_BORDER, C_ACCENT }, k, n = 0, x, y, sx, sy;
    XColor xc;
    for (k = 1; k < 4; k++)
        if (XParseColor(dpy, DefaultColormap(dpy, scr), col_str[layer_col[k]], &xc))
            rgb[k] = (unsigned long)(xc.red >> 8) << 16 | (unsigned long)(xc.green >> 8) << 8 | (xc.blue >> 8);
    for (k = 0; k < 3; k++) n += 2 + sizes[k] * sizes[k];
    if (!(p = data = malloc((size_t)n * sizeof *data))) return;
    for (k = 0; k < 3; k++) {
        int sz = sizes[k];
        *p++ = (unsigned long)sz;
        *p++ = (unsigned long)sz;
        for (y = 0; y < sz; y++)
            for (x = 0; x < sz; x++, p++) {
                unsigned long r = 0, g = 0, b = 0, a = 0;
                for (sy = 0; sy < 4; sy++)
                    for (sx = 0; sx < 4; sx++) {
                        int l = icon_layer((x + (sx + 0.5) / 4) * 256.0 / sz, (y + (sy + 0.5) / 4) * 256.0 / sz);
                        if (!l) continue;
                        r += rgb[l] >> 16; g += rgb[l] >> 8 & 255; b += rgb[l] & 255; a++;
                    }
                *p = a ? (a * 255 / 16) << 24 | (r / a) << 16 | (g / a) << 8 | (b / a) : 0;
            }
    }
    XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_ICON", False), XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)data, n);
    free(data);
}

/* ------------------------------------------------------------------------- */
/* One tinyvidx per display: files opened later are handed to it             */
/* ------------------------------------------------------------------------- */
/* The tinyvidx running owns the selection TINYVIDX_INSTANCE. A second one
 * started with files appends a block to the TINYVIDX_COMMAND property of
 * the owner's window and exits: a mode letter (P play, E add, R raise),
 * then each path after a newline, then a 0 byte. Appending is atomic, so
 * several started at once (a file manager opening files one by one) do not
 * mix; the owner reads and deletes the property in one request. */
static int handover_failed;

static int handover_error(Display *d, XErrorEvent *e)
{
    (void)d; (void)e;
    handover_failed = 1;            /* e.g. the owner went away meanwhile */
    return 0;
}

static int hand_over(char **paths, int n, char mode)
{
    Window owner = XGetSelectionOwner(dpy, a_instance);
    char *buf, abs[PATH_MAX];
    size_t len = 1, cap = 1, l;
    int i;
    XErrorHandler old;
    if (owner == None) return 0;
    for (i = 0; i < n; i++) cap += strlen(paths[i]) + PATH_MAX + 2;
    if (!(buf = malloc(cap + 1))) return 0;
    buf[0] = mode;
    for (i = 0; i < n; i++) {
        absolute(abs, sizeof abs, NULL, paths[i]);
        l = strlen(abs);
        buf[len++] = '\n';
        memcpy(buf + len, abs, l);
        len += l;
    }
    buf[len++] = '\0';
    handover_failed = 0;
    old = XSetErrorHandler(handover_error);
    XChangeProperty(dpy, owner, a_command, XA_STRING, 8, PropModeAppend, (unsigned char *)buf, (int)len);
    XSync(dpy, False);
    XSetErrorHandler(old);
    free(buf);
    return !handover_failed;
}

static void raise_window(void)
{
    XEvent e;
    XMapRaised(dpy, win);
    memset(&e, 0, sizeof e);            /* and ask the window manager for the focus */
    e.xclient.type = ClientMessage;
    e.xclient.window = win;
    e.xclient.message_type = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    e.xclient.format = 32;
    e.xclient.data.l[0] = 1;            /* from an application */
    XSendEvent(dpy, RootWindow(dpy, scr), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
}

static void take_commands(void)
{
    Atom type;
    int fmt;
    unsigned long n = 0, after;
    unsigned char *data = NULL;
    char *p, *end, *nextp;
    if (XGetWindowProperty(dpy, win, a_command, 0, 1L << 24, True, AnyPropertyType,
                           &type, &fmt, &n, &after, &data) != Success || !data) return;
    for (p = (char *)data, end = p + n; p < end; p = nextp) {
        char mode = *p, *line, *save = NULL;
        int before = ntr, added = 0;
        nextp = p + strlen(p) + 1;          /* before strtok_r() cuts it up */
        if (!mode) continue;
        for (line = strtok_r(p + 1, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
            added += add_path(line, 1, 0);
        if (mode == 'P' && added) play(before, 1);
        if (mode == 'E' && added) msg(0, "Added %d video%s", added, added == 1 ? "" : "s");
        if (mode != 'E') raise_window();
        need_draw = 1;
    }
    XFree(data);
}

static void setup_x(int start_fs)
{
    const xbf_font *f = NULL;
    int i, w, h;
    XSizeHints *hints;
    XSetWindowAttributes at;
    XColor black;
    Pixmap pm;
    static const char cls[] = XP_NAME "\0TinyVidX";
    static const char none[1] = { 0 };

    for (i = 0; i < NFONTS; i++) if (!strcmp(fonts[i].name, cfg.font)) f = fonts[i].font;
    if (!f) { msg(1, "Font %s is not built in; using 6x13", cfg.font); f = &xbf_fixed_6x13; }
    ui_scale = cfg.scale ? cfg.scale : DisplayHeight(dpy, scr) >= 2000 ? DisplayHeight(dpy, scr) / 1000 : 1;
    ui_font = f;
    for (i = 0; i < NCOL; i++) col[i] = alloc_col(col_str[i], "#808080");

    U = f->height * ui_scale;
    w = cfg.width * U / 13;
    h = cfg.height * U / 13;
    if (w > DisplayWidth(dpy, scr)) w = DisplayWidth(dpy, scr);
    if (h > DisplayHeight(dpy, scr)) h = DisplayHeight(dpy, scr);
    win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0, (unsigned)w, (unsigned)h, 0, col[C_FG], col[C_PANEL_BG]);
    win_w = w;
    win_h = h;
    XStoreName(dpy, win, XP_NAME);
    XChangeProperty(dpy, win, XA_WM_CLASS, XA_STRING, 8, PropModeReplace, (const unsigned char *)cls, sizeof cls);
    a_wm_protocols = XInternAtom(dpy, "WM_PROTOCOLS", False);
    a_wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    a_net_wm_name = XInternAtom(dpy, "_NET_WM_NAME", False);
    a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    a_net_wm_state = XInternAtom(dpy, "_NET_WM_STATE", False);
    a_net_fullscreen = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
    ewmh_fs = has_atom(RootWindow(dpy, scr), XInternAtom(dpy, "_NET_SUPPORTED", False), a_net_fullscreen);
    XSetWMProtocols(dpy, win, &a_wm_delete, 1);
    if ((hints = XAllocSizeHints())) {
        hints->flags = PMinSize;
        hints->min_width = 320 * U / 13;
        hints->min_height = 200 * U / 13;
        XSetWMNormalHints(dpy, win, hints);
        XFree(hints);
    }
    set_icon();
    XSelectInput(dpy, win, ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
                 PointerMotionMask | LeaveWindowMask | StructureNotifyMask | PropertyChangeMask);

    vwin = XCreateSimpleWindow(dpy, win, 0, 0, 1, 1, 0, 0, BlackPixel(dpy, scr));
    XSelectInput(dpy, vwin, ExposureMask);
    XMapWindow(dpy, vwin);
    at.event_mask = ButtonPressMask | PointerMotionMask | LeaveWindowMask;
    shield = XCreateWindow(dpy, win, 0, 0, 1, 1, 0, 0, InputOnly, CopyFromParent, CWEventMask, &at);
    XMapWindow(dpy, shield);
    pm = XCreateBitmapFromData(dpy, win, none, 1, 1);
    memset(&black, 0, sizeof black);
    blank = XCreatePixmapCursor(dpy, pm, pm, &black, &black, 0, 0);
    XFreePixmap(dpy, pm);

    gc = XCreateGC(dpy, win, 0, NULL);
    XSetGraphicsExposures(dpy, gc, False);
    tx = xbf_create(dpy, win, f, ui_scale);
    if (!tx) { fprintf(stderr, XP_NAME ": cannot upload the font\n"); exit(1); }
    U = xbf_line_height(tx);
    A = xbf_ascent(tx);
    PAD = U / 2 > 3 ? U / 2 : 3;
    dnd_init();
    XSetErrorHandler(x_error);
    set_window_title();
    if (cfg.single_instance && XGetSelectionOwner(dpy, a_instance) == None)
        XSetSelectionOwner(dpy, a_instance, win, CurrentTime);
    if (start_fs && ewmh_fs) {              /* asked for before mapping */
        XChangeProperty(dpy, win, a_net_wm_state, XA_ATOM, 32, PropModeReplace, (unsigned char *)&a_net_fullscreen, 1);
        fs = 1;
    }
    layout();
    XMapWindow(dpy, win);
    if (start_fs && !ewmh_fs) set_fullscreen(1);
}

static void event(XEvent *e)
{
    switch (e->type) {
    case Expose:
        if (e->xexpose.count) break;
        if (e->xexpose.window == hwin) draw_help(); else need_draw = 1;
        break;
    case ConfigureNotify:
        if (e->xconfigure.window == win && (e->xconfigure.width != win_w || e->xconfigure.height != win_h)) {
            win_w = e->xconfigure.width;
            win_h = e->xconfigure.height;
            if (hwin) toggle_help();
            need_draw = 1;
        }
        break;
    case KeyPress: key(&e->xkey); break;
    case ButtonPress: press(&e->xbutton); break;
    case ButtonRelease: release(&e->xbutton); break;
    case MotionNotify:
        over_picture = e->xmotion.window == shield;
        if (over_picture) { last_motion = now_ms(); hide_pointer(0); }
        else if (e->xmotion.window == win) motion(e->xmotion.x, e->xmotion.y);
        break;
    case LeaveNotify:
        if (e->xcrossing.window == shield) { over_picture = 0; hide_pointer(0); }
        else if (!seek_drag && (hover >= 0 || hover_row >= 0 || hover_bar)) { hover = hover_row = -1; hover_bar = 0; need_draw = 1; }
        break;
    case ClientMessage: {
        XClientMessageEvent *m = &e->xclient;
        if (m->message_type == a_wm_protocols && (Atom)m->data.l[0] == a_wm_delete) quit();
        else if (m->message_type == dnd.XdndEnter)    dnd_enter(m);
        else if (m->message_type == dnd.XdndPosition) dnd_position(m);
        else if (m->message_type == dnd.XdndLeave)    { dnd.active = 0; dnd.source = None; need_draw = 1; }
        else if (m->message_type == dnd.XdndDrop)     dnd_drop(m);
        break;
    }
    case PropertyNotify:
        if (e->xproperty.atom == a_command && e->xproperty.state == PropertyNewValue) take_commands();
        else if (e->xproperty.atom == a_net_wm_state && ewmh_fs)
            now_fullscreen(has_atom(win, a_net_wm_state, a_net_fullscreen));
        break;
    case SelectionRequest: {            /* TINYVIDX_INSTANCE holds no data: refuse */
        XEvent r;
        memset(&r, 0, sizeof r);
        r.xselection.type = SelectionNotify;
        r.xselection.requestor = e->xselectionrequest.requestor;
        r.xselection.selection = e->xselectionrequest.selection;
        r.xselection.target = e->xselectionrequest.target;
        r.xselection.property = None;
        r.xselection.time = e->xselectionrequest.time;
        XSendEvent(dpy, r.xselection.requestor, False, NoEventMask, &r);
        break;
    }
    case SelectionNotify:
        if (e->xselection.selection == dnd.XdndSelection) dnd_selection(&e->xselection);
        break;
    }
}

static void usage(void)
{
    printf("usage: " XP_NAME " [-c rcfile] [-d] [-e] [-f] [-n] [file | folder | playlist.m3u ...]\n"
           "  -c FILE  read this rc file\n"
           "  -d       print the settings in effect as an rc file, and exit\n"
           "  -e       add the files to the playlist without playing them\n"
           "  -f       start in fullscreen\n"
           "  -n       a new tinyvidx, even if one is running\n"
           "  -V       print the version (also --version)\n"
           "Files named here are added and the first one plays; with none, the last\n"
           "session's playlist comes back. If tinyvidx is running already, the files\n"
           "go to it (or it comes to the front). Press ? in the window for the keys.\n");
}

int main(int argc, char **argv)
{
    int i, files = 0, dump = 0, restored = 0, rc_given = 0, enqueue = 0, new_one = 0, full = 0;
    char **fargs = calloc((size_t)argc + 1, sizeof *fargs);
    struct sigaction sa;

    if (!fargs) return 1;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-c") && i + 1 < argc) { copy(rc_path, sizeof rc_path, argv[++i]); rc_given = 1; }
        else if (!strcmp(argv[i], "-d")) dump = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        else if (!strcmp(argv[i], "-V") || !strcmp(argv[i], "--version")) { puts(XP_NAME " " XP_VERSION); return 0; }
        else if (!strcmp(argv[i], "-e")) enqueue = 1;
        else if (!strcmp(argv[i], "-f")) full = 1;
        else if (!strcmp(argv[i], "-n")) new_one = 1;
        else if (!strcmp(argv[i], "--")) { while (++i < argc) fargs[files++] = argv[i]; }
        else if (argv[i][0] == '-' && argv[i][1]) { usage(); return 2; }
        else fargs[files++] = argv[i];
    }
    set_defaults();
    config_paths();
    read_rc(rc_path, rc_given || getenv("TINYVIDXRC") != NULL);
    if (dump) { dump_rc(stdout); return 0; }
    volume = cfg.volume;
    show_list = cfg.playlist;
    srand((unsigned)time(NULL) ^ (unsigned)getpid());

    if (pipe(sig_pipe)) return 1;
    for (i = 0; i < 2; i++) {
        fcntl(sig_pipe[i], F_SETFL, O_NONBLOCK);
        fcntl(sig_pipe[i], F_SETFD, FD_CLOEXEC);
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGCHLD, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, XP_NAME ": cannot open display\n"); return 1; }
    fcntl(ConnectionNumber(dpy), F_SETFD, FD_CLOEXEC);
    scr = DefaultScreen(dpy);
    a_instance = XInternAtom(dpy, "TINYVIDX_INSTANCE", False);
    a_command = XInternAtom(dpy, "TINYVIDX_COMMAND", False);
    if (cfg.single_instance && !new_one && hand_over(fargs, files, !files ? 'R' : enqueue ? 'E' : 'P'))
        return 0;                       /* the tinyvidx running has them */
    if (!cfg.start_dir[0]) { const char *h = getenv("HOME"); copy(cfg.start_dir, sizeof cfg.start_dir, h ? h : "/"); }
    copy(last_dir, sizeof last_dir, cfg.start_dir);

    /* Files named: they are the playlist, and the first plays. With -e they
       are added to the last session's playlist instead, and nothing plays.
       Volume and places in videos come back either way. */
    if (cfg.remember) {
        restored = load_m3u(state_path, 1);
        if (files && !enqueue) { clear_tracks(); restored = 0; }
        if (cur >= ntr) cur = -1;
        sel = clampi(sel, 0, ntr ? ntr - 1 : 0);
    }
    for (i = 0; i < files; i++) add_user_path(fargs[i]);
    free(fargs);
    setup_x(full && files && !enqueue && ntr);
    if (files && !enqueue && ntr) play(0, 1);
    else if (restored) msg(0, "%d video%s from last time" DOT "Enter plays", restored, restored == 1 ? "" : "s");

    while (!quit_now) {
        fd_set rd;
        struct timeval tv, *tvp = NULL;
        int xfd = ConnectionNumber(dpy), maxfd = xfd, st;
        long long now, until = 0;
        pid_t p;

        while (!quit_now && XPending(dpy)) {
            XEvent e;
            XNextEvent(dpy, &e);
            event(&e);
        }
        if (quit_now) break;
        if (got_quit) { quit(); break; }
        while ((p = waitpid(-1, &st, WNOHANG)) > 0) {
            if (p == player) player_ended(st);
            else if (p == dlg_pid) dlg_pid = 0;
        }

        /* what is due, and when the next thing is */
        now = now_ms();
        if (msg_until && now >= msg_until) { msg_until = 0; need_draw = 1; }
        if (click_at && now >= click_at + 350) picture_click();
        if (over_picture && !pointer_hidden && player && !paused && now >= last_motion + 2000) hide_pointer(1);
        if (pointer_hidden && (!player || paused)) hide_pointer(0);
        if (need_draw) draw();
        if (msg_until) until = msg_until;
        if (click_at && (!until || click_at + 350 < until)) until = click_at + 350;
        if (over_picture && !pointer_hidden && player && !paused && (!until || last_motion + 2000 < until))
            until = last_motion + 2000;
        if (until) {
            now = until > now ? until - now : 0;
            tv.tv_sec = (long)(now / 1000);
            tv.tv_usec = (long)(now % 1000) * 1000;
            tvp = &tv;
        }

        FD_ZERO(&rd);
        FD_SET(xfd, &rd);
        FD_SET(sig_pipe[0], &rd);
        if (sig_pipe[0] > maxfd) maxfd = sig_pipe[0];
        if (player_fd >= 0) { FD_SET(player_fd, &rd); if (player_fd > maxfd) maxfd = player_fd; }
        if (dlg_fd >= 0) { FD_SET(dlg_fd, &rd); if (dlg_fd > maxfd) maxfd = dlg_fd; }
        XFlush(dpy);
        if (XEventsQueued(dpy, QueuedAlready)) continue;
        if (select(maxfd + 1, &rd, NULL, NULL, tvp) < 0) continue;
        if (FD_ISSET(sig_pipe[0], &rd)) { char b[64]; while (read(sig_pipe[0], b, sizeof b) > 0) ; }
        if (player_fd >= 0 && FD_ISSET(player_fd, &rd)) read_player(0);
        if (dlg_fd >= 0 && FD_ISSET(dlg_fd, &rd)) read_dialog();
    }
    XCloseDisplay(dpy);
    return 0;
}
