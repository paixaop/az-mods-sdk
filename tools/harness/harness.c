/* SPDX-License-Identifier: GPL-3.0-only
 *
 * harness: load a community mod the way the AZ-MODS core does, against a stub az_core_v1,
 * and check that it behaves.
 *
 *     harness MOD.so ID MAX_REDRAWS_PER_SEC [--functional]
 *
 * The mod runs in a child process. Through a fake core it gets several soaks of 1000 ticks
 * (deck states that change every tick, odd values, page areas from full screen to tiny,
 * theme switches, clock steps, random knob, click, tap and BACK events, deck events, screen
 * changes, a reload), then,
 * with --functional, the scenarios written for that mod. Each check prints one line:
 *
 *     CHECK <name> PASS|FAIL|NOT-MEASURED <detail>
 *
 * and the exit status is 0 only if every check passed. What each check asserts:
 *
 *   init         init() returns 0, registers one screen with on_draw (or, for a mod with no
 *                page, a surface or a deck-event listener), keeps the ABI contract
 *   no-crash     the child ran to the end (no signal, no sanitizer abort)
 *   draw-area    every rectangle, checkbox, line, image and text box lies inside the page
 *                (or surface) area
 *   draw-context drawing services are called only from on_draw or on_paint, with the context
 *                it got
 *   text-size    every text size handed to draw_text / text_width is 8..96
 *   no-io        no file, process, sleep or network call from tick, a page or surface callback
 *                or a deck-event, confirm or post_ui callback
 *   no-alloc     no heap allocation from those callbacks
 *   redraw-rate  request_redraw from tick stays within MAX per simulated second (+slack)
 *   log-quiet    at most 30 log lines per 1000-tick soak (logging on change only)
 *   api          deck numbers 0..3, sane buffer sizes, valid settings keys, no hooks, no
 *                disk services (data_dir, assets_dir) outside init, surfaces and deck-event
 *                listeners registered from init, post_ui callbacks inside the mod
 *   functional   the mod's own scenarios (--functional, and a harness built with
 *                AZ_HARNESS_SCENARIOS; see harness_scenarios below)
 *
 * no-io and no-alloc are measured by iocount.so (LD_PRELOAD); without it they print
 * NOT-MEASURED. The clock is simulated: this program defines clock_gettime, time and
 * gettimeofday, and is linked with -rdynamic so the mod's calls resolve here.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "azmod-mod.h"

/* helpers for a mod's scenarios (AZ_HARNESS_SCENARIOS): unused in a harness built without */
#define SCENARIO_API __attribute__((unused))

#define T0_WALL 1791662400LL          /* the simulated wall clock starts here (UTC) */
#define TICK_NS 33333333LL
#define NS 1000000000LL

/* ---- the simulated clock ---------------------------------------------------------------- */

/* half a second past a whole second, so tick boundaries never sit exactly on one */
static _Atomic int64_t mono_ns = 5000 * NS + NS / 2;
static _Atomic int64_t wall_ns = T0_WALL * NS + NS / 2;

#ifdef CLOCK_REALTIME_COARSE
#define IS_WALL(id) ((id) == CLOCK_REALTIME || (id) == CLOCK_REALTIME_COARSE)
#else
#define IS_WALL(id) ((id) == CLOCK_REALTIME)
#endif

int clock_gettime(clockid_t id, struct timespec *ts)
{
    int64_t v = atomic_load_explicit(IS_WALL(id) ? &wall_ns : &mono_ns, memory_order_relaxed);
    ts->tv_sec = (time_t)(v / NS);
    ts->tv_nsec = (long)(v % NS);
    return 0;
}

time_t time(time_t *t)
{
    time_t v = (time_t)(atomic_load_explicit(&wall_ns, memory_order_relaxed) / NS);
    if (t) *t = v;
    return v;
}

#if defined(__GLIBC__) && (__GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 31))
int gettimeofday(struct timeval *__restrict tv, __timezone_ptr_t tz)
#else
int gettimeofday(struct timeval *__restrict tv, void *__restrict tz)
#endif
{
    (void)tz;
    int64_t v = atomic_load_explicit(&wall_ns, memory_order_relaxed);
    tv->tv_sec = (time_t)(v / NS);
    tv->tv_usec = (suseconds_t)(v % NS / 1000);
    return 0;
}

static void hs_advance(void);
static void banner_message_tick(void);
static void advance(int64_t ns)
{
    atomic_fetch_add_explicit(&mono_ns, ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&wall_ns, ns, memory_order_relaxed);
    banner_message_tick();
    hs_advance();
}

/* ---- checks ----------------------------------------------------------------------------- */

enum { K_INIT,
       K_AREA,
       K_CTX,
       K_PX,
       K_IO,
       K_ALLOC,
       K_REDRAW,
       K_LOG,
       K_API,
       K_FUNC,
       NK };
static const char *const KNAME[NK] = {
    "init",
    "draw-area",
    "draw-context",
    "text-size",
    "no-io",
    "no-alloc",
    "redraw-rate",
    "log-quiet",
    "api",
    "functional",
};
static unsigned long kfails[NK];
static char kfirst[NK][240];
static pthread_mutex_t fail_mu = PTHREAD_MUTEX_INITIALIZER;
static int kmeasured[NK];

static void fail(int k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail(int k, const char *fmt, ...)
{
    pthread_mutex_lock(&fail_mu);
    if (kfails[k]++ == 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(kfirst[k], sizeof kfirst[k], fmt, ap);
        va_end(ap);
    }
    pthread_mutex_unlock(&fail_mu);
}

/* ---- the counters in iocount.so (absent in the sanitizer run) ----------------------------- */

static void (*azt_arm)(int);
static void (*azt_counts)(unsigned long *, unsigned long *, const char **, const char **);

static void arm(int on)
{
    if (azt_arm) azt_arm(on);
}

/* ---- the stub core ------------------------------------------------------------------------ */

struct az_draw {
    unsigned magic;
};
enum { CTX_NONE,
       CTX_INIT,
       CTX_TICK,
       CTX_DRAW,
       CTX_INPUT,
       CTX_ENTER,
       CTX_UI,
       CTX_FRAME };
static const char *const CTXNAME[] = { "outside", "init", "tick", "on_draw", "on_input", "on_enter",
                                       "a UI callback", "on_frame" };

static const char *mod_id;
static __thread int ctx = CTX_NONE;
static struct az_draw draw_ctx = { 0xA2D7A2D7u }, *cur_d;
static az_rect cur_area;
static int cur_row = 60;
static int theme = 2;
static const az_screen_v1 *screen;
static int screens_registered;

/* what tick and the page asked for */
static unsigned long redraw_tick, redraw_input, redraw_pending;
static unsigned long log_lines;
static char last_log[400];
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;

/* the last frame's text, for the functional scenarios */
#define FRAME_MAX 160
static char frame[FRAME_MAX][200];
static int frame_n;

/* the decks. The mod's own threads read them (deck_info, deck_grid) while the soaks change
 * them, so every change and every read holds dmu. */
static struct {
    int count;
    int loaded[4];
    int playing[4];
    double bpm[4];
    double phase[4];       /* position in the beat, 0..1; -1 = no grid */
    char title[4][400];
    char artist[4][128];
    _Atomic int view;   /* AZ_VIEW_*, read even when no UI callback is active */
} D;
static pthread_mutex_t dmu = PTHREAD_MUTEX_INITIALIZER;

/* settings, kept across reloads as the core keeps them */
static struct {
    char key[40];
    int val;
} cfg_i[32];
static struct {
    char key[40];
    char val[128];
} cfg_s[16];
static int ncfg_i, ncfg_s;
static pthread_mutex_t cfg_mu = PTHREAD_MUTEX_INITIALIZER;

static int key_ok(const char *key)
{
    if (!key) return 0;
    size_t n = strlen(key);
    if (n == 0 || n > 31) return 0;
    for (const char *p = key; *p; p++)
        if (*p == '=' || *p == '$' || *p == '\n' || *p == '\r') return 0;
    return 1;
}

/* A reload stands for a restart of the program, which ends every thread the mod started.
 * The harness cannot stop a thread from outside, so once a reload begins, each thread from
 * an earlier lifetime is parked for good at its next core call, and load_mod waits for that
 * before calling init again. Without this, the new init and an old thread would share the
 * mod's globals, which never happens on the deck. */
static int lifetime = 1;                /* atomic: bumped by each reload of a mod with threads */
static __thread int thread_lifetime;    /* 0 on threads the harness did not start for the mod */
static pthread_mutex_t park_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t park_cv = PTHREAD_COND_INITIALIZER;
/* Workers that have neither returned nor parked, under park_mu. */
static int nthreads, nretiring;

static int mod_thread_stale(void)
{
    return thread_lifetime && thread_lifetime != __atomic_load_n(&lifetime, __ATOMIC_ACQUIRE);
}

static void lifetime_gate(void)
{
    if (!mod_thread_stale()) return;
    /* Parking is permanent. A cancellation cleanup would otherwise decrement a second time. */
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    pthread_mutex_lock(&park_mu);
    nretiring--;
    pthread_cond_broadcast(&park_cv);
    for (;;) pthread_cond_wait(&park_cv, &park_mu);
}

static int check_id(const char *id, const char *what)
{
    lifetime_gate();
    int valid = id && mod_id && strcmp(id, mod_id) == 0;
    if (!valid) fail(K_API, "%s called with id \"%s\"", what, id ? id : "(null)");
    return valid;
}

/* Lookup and storage helpers below hold cfg_mu in their callers. */
static int cfg_find_int(const char *key)
{
    for (int i = 0; i < ncfg_i; i++)
        if (!strcmp(cfg_i[i].key, key)) return i;
    return -1;
}

static int cfg_find_str(const char *key)
{
    for (int i = 0; i < ncfg_s; i++)
        if (!strcmp(cfg_s[i].key, key)) return i;
    return -1;
}

static void cfg_write_int(const char *key, int val)
{
    int slot = cfg_find_int(key);
    if (slot < 0) {
        if (ncfg_i == (int)(sizeof cfg_i / sizeof cfg_i[0])) return;
        slot = ncfg_i++;
        snprintf(cfg_i[slot].key, sizeof cfg_i[slot].key, "%s", key);
    }
    cfg_i[slot].val = val;
}

static size_t cfg_copy_text(char *dst, size_t capacity, const char *src)
{
    size_t length = strnlen(src, capacity - 1);
    /* If the first excluded byte continues a character, drop the partial character. */
    while (length && ((unsigned char)src[length] & 0xc0) == 0x80) length--;
    memmove(dst, src, length);
    dst[length] = '\0';
    return length;
}

static void cfg_clean_text(char dst[128], const char *src)
{
    /* Keep one extra byte so cfg_copy_text can detect a partial final character. */
    char clean[129];
    size_t length = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && length < sizeof clean - 1; p++)
        if (*p >= 0x20 && *p != 0x7f) clean[length++] = (char)*p;
    clean[length] = '\0';
    cfg_copy_text(dst, sizeof cfg_s[0].val, clean);
}

static void cfg_write_str(const char *key, const char *val)
{
    int slot = cfg_find_str(key);
    if (slot < 0) {
        if (ncfg_s == (int)(sizeof cfg_s / sizeof cfg_s[0])) return;
        slot = ncfg_s++;
        snprintf(cfg_s[slot].key, sizeof cfg_s[slot].key, "%s", key);
    }
    cfg_clean_text(cfg_s[slot].val, val);
}

SCENARIO_API static int cfg_int(const char *key, int def)
{
    pthread_mutex_lock(&cfg_mu);
    int slot = cfg_find_int(key);
    int val = slot >= 0 ? cfg_i[slot].val : def;
    pthread_mutex_unlock(&cfg_mu);
    return val;
}

static int s_cfg_get(const char *id, const char *key, int def)
{
    check_id(id, "cfg_get");
    if (!key_ok(key)) {
        fail(K_API, "cfg_get with a bad key");
        return def;
    }
    return cfg_int(key, def);
}

static void s_cfg_set(const char *id, const char *key, int val)
{
    check_id(id, "cfg_set");
    if (!key_ok(key)) {
        fail(K_API, "cfg_set with a bad key");
        return;
    }
    pthread_mutex_lock(&cfg_mu);
    cfg_write_int(key, val);
    pthread_mutex_unlock(&cfg_mu);
}

static int cfg_read_str(const char *key, char *buf, size_t n, const char *def)
{
    pthread_mutex_lock(&cfg_mu);
    int slot = key ? cfg_find_str(key) : -1;
    const char *src = slot >= 0 ? cfg_s[slot].val : def;
    size_t length = cfg_copy_text(buf, n, src ? src : "");
    pthread_mutex_unlock(&cfg_mu);
    /* Poison the unused bytes even when the buffer itself supplied the default. */
    memset(buf + length + 1, 'U', n - length - 1);
    return (int)length;
}

static int s_cfg_get_str(const char *id, const char *key, char *buf, int n, const char *def)
{
    check_id(id, "cfg_get_str");
    if (!buf || n <= 0 || n > 65536) {
        fail(K_API, "cfg_get_str with buffer size %d", n);
        return 0;
    }
    if (!key_ok(key)) {
        fail(K_API, "cfg_get_str with a bad key");
        key = NULL;
    }
    return cfg_read_str(key, buf, (size_t)n, def);
}

static void s_cfg_set_str(const char *id, const char *key, const char *val)
{
    check_id(id, "cfg_set_str");
    if (!key_ok(key) || !val) {
        fail(K_API, "cfg_set_str with a bad key or value");
        return;
    }
    pthread_mutex_lock(&cfg_mu);
    cfg_write_str(key, val);
    pthread_mutex_unlock(&cfg_mu);
}

SCENARIO_API static const char *cfg_str(const char *key)
{
    static __thread char snapshots[sizeof cfg_s / sizeof cfg_s[0]][sizeof cfg_s[0].val];
    pthread_mutex_lock(&cfg_mu);
    int slot = cfg_find_str(key);
    if (slot >= 0) memcpy(snapshots[slot], cfg_s[slot].val, sizeof snapshots[0]);
    pthread_mutex_unlock(&cfg_mu);
    return slot >= 0 ? snapshots[slot] : NULL;
}

static void s_log(const char *id, const char *fmt, ...)
{
    check_id(id, "log");
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&log_mu);
    vsnprintf(last_log, sizeof last_log, fmt, ap);
    log_lines++;
    pthread_mutex_unlock(&log_mu);
    va_end(ap);
}

static int s_claim_hook(const char *id, uintptr_t addr, void *hook, void **orig)
{
    (void)id;
    (void)addr;
    (void)hook;
    (void)orig;
    fail(K_API, "claim_hook called by a \"firmware\": [\"any\"] mod");
    return 1;
}

static int s_deck_for(void *p)
{
    (void)p;
    return -1;
}

static const char *s_fw_tag(void) { return "ep147-0123456789abcdef"; }

static int s_register_screen(const char *id, const az_screen_v1 *scr)
{
    check_id(id, "register_screen");
    if (ctx != CTX_INIT) fail(K_API, "register_screen from %s", CTXNAME[ctx]);
    if (!scr || scr->size < (int)(offsetof(az_screen_v1, user) + sizeof scr->user) || !scr->on_draw) return 1;
    if (screen == scr) return 0; /* the same page may also have a Mod Menu shortcut */
    screen = scr;
    screens_registered++;
    return 0;
}

/* A screen row supplies the same page that register_screen exposes. Other row
 * kinds need their own harness interaction model and remain unsupported here. */
static int row_screen_valid(const az_row_v1 *row)
{
    return row && row->size >= (int)sizeof *row && row->key && key_ok(row->key) &&
           strlen(row->key) <= 24 && row->label && row->kind == AZ_ROW_SCREEN && row->screen;
}
static int s_register_row(const char *id, const az_row_v1 *row)
{
    check_id(id, "register_row");
    if (ctx != CTX_INIT || !row_screen_valid(row)) return -1;
    return s_register_screen(id, row->screen) == 0 ? screens_registered - 1 : -1;
}

static int in_draw(const az_draw *d, const char *what)
{
    if (ctx != CTX_DRAW) {
        fail(K_CTX, "%s from %s", what, CTXNAME[ctx]);
        return 0;
    }
    if (d != cur_d || !d || d->magic != draw_ctx.magic) {
        fail(K_CTX, "%s with a stale paint context", what);
        return 0;
    }
    return 1;
}

static void check_rgb(uint32_t rgb, const char *what)
{
    if (rgb > 0xFFFFFF) fail(K_API, "%s color 0x%" PRIx32 " is not 0xRRGGBB", what, rgb);
}

static void check_box(const char *what, int x, int y, int w, int h, const char *s)
{
    az_rect a = cur_area;
    if (w < 0 || h < 0 || x < a.x || y < a.y || (int64_t)x + w > (int64_t)a.x + a.w ||
        (int64_t)y + h > (int64_t)a.y + a.h)
        fail(K_AREA, "%s %s%s%sat (%d,%d %dx%d) outside area (%d,%d %dx%d)", what,
             s ? "\"" : "", s ? s : "", s ? "\" " : "", x, y, w, h, a.x, a.y, a.w, a.h);
}

/* Glyph widths close enough to the menu font for layout checks: digits and capitals are
 * wide, spaces narrow, anything outside ASCII full width. */
static int s_text_width(const char *s, int px)
{
    if (ctx != CTX_DRAW) fail(K_CTX, "text_width from %s", CTXNAME[ctx]);
    if (px < 8 || px > 96) fail(K_PX, "text_width at %d px", px);
    if (!s) {
        fail(K_API, "text_width(NULL)");
        return 0;
    }
    int64_t w = 0;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++, n++) {
        if (n > 4096) {
            fail(K_API, "text_width on a string over 4 KB");
            break;
        }
        if ((*p & 0xC0) == 0x80) continue;                  /* UTF-8 continuation */
        if (*p >= 0x80) w += px;
        else if (*p == ' ') w += px * 3 / 10;
        else if ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z')) w += px * 62 / 100;
        else w += px * 52 / 100;
    }
    return (int)w;
}

static void record_text(const char *s)
{
    if (frame_n < FRAME_MAX) snprintf(frame[frame_n++], sizeof frame[0], "%s", s);
}

static void s_draw_header(az_draw *d, const char *title)
{
    if (!in_draw(d, "draw_header")) return;
    if (!title) fail(K_API, "draw_header(NULL)");
    else record_text(title);
}

static void s_draw_text(az_draw *d, int x, int y, const char *s, int px, uint32_t rgb)
{
    if (!in_draw(d, "draw_text")) return;
    if (!s) {
        fail(K_API, "draw_text(NULL)");
        return;
    }
    if (px < 8 || px > 96) fail(K_PX, "draw_text \"%s\" at %d px", s, px);
    check_rgb(rgb, "draw_text");
    int saved = ctx;
    int w = s_text_width(s, px < 8 ? 8 : px > 96 ? 96
                                                 : px);
    ctx = saved;
    check_box("text", x, y, w, px * 3 / 2, s);
    record_text(s);
}

static void s_fill_rect(az_draw *d, int x, int y, int w, int h, uint32_t rgb)
{
    if (!in_draw(d, "fill_rect")) return;
    check_rgb(rgb, "fill_rect");
    check_box("fill_rect", x, y, w, h, NULL);
}

static void s_draw_rect(az_draw *d, int x, int y, int w, int h, int width, uint32_t rgb)
{
    if (!in_draw(d, "draw_rect")) return;
    check_rgb(rgb, "draw_rect");
    if (width < 1 || width > 64) fail(K_API, "draw_rect line width %d", width);
    check_box("draw_rect", x, y, w, h, NULL);
}

static void s_draw_checkbox(az_draw *d, int x, int y, int size, int on, int hl)
{
    (void)on;
    (void)hl;
    if (!in_draw(d, "draw_checkbox")) return;
    check_box("checkbox", x, y, size, size, NULL);
}

static const uint32_t PALETTE[2][5] = {
    { 0xECECEC, 0x8A8F99, 0xF28C28, 0x111111, 0x16171B },    /* dark */
    { 0x1A1A1A, 0x6B6F78, 0xF28C28, 0xFFFFFF, 0xF4F1EA },    /* Day */
};

static uint32_t s_color(int role)
{
    if (ctx != CTX_DRAW) fail(K_CTX, "color from %s", CTXNAME[ctx]);
    if (role < AZ_COL_TEXT || role > AZ_COL_BG) {
        fail(K_API, "color(%d)", role);
        return 0;
    }
    return PALETTE[theme == 1][role];
}

static int s_row_height(az_draw *d)
{
    if (!in_draw(d, "row_height")) return cur_row;
    return cur_row;
}

static void s_request_redraw(void)
{
    if (ctx == CTX_TICK) redraw_tick++;
    else redraw_input++;
    redraw_pending = 1;
}

static int deck_ok(int deck, const char *what)
{
    lifetime_gate();
    if (ctx == CTX_NONE) fail(K_API, "%s from outside a callback", what);
    if (deck < 0 || deck > 3) {
        fail(K_API, "%s(%d): decks are 0..3", what, deck);
        return 0;
    }
    return 1;
}

static int s_deck_count(void)
{
    lifetime_gate();
    return D.count;
}
static int s_deck_loaded(int deck) { return deck_ok(deck, "deck_loaded") ? D.loaded[deck] : 0; }
static double s_deck_bpm(int deck) { return deck_ok(deck, "deck_bpm") ? D.bpm[deck] : 0.0; }

static int s_deck_title(int deck, char *buf, int n)
{
    if (!buf || n <= 0 || n > 65536) {
        fail(K_API, "deck_title buffer size %d", n);
        return 0;
    }
    memset(buf, 'U', (size_t)n);                /* the whole buffer is the core's to fill */
    buf[0] = '\0';
    if (!deck_ok(deck, "deck_title") || !D.loaded[deck]) return 0;
    int len = (int)strlen(D.title[deck]);
    if (len > n - 1) len = n - 1;
    memcpy(buf, D.title[deck], (size_t)len);
    buf[len] = '\0';
    return len;
}

static int s_ui_theme(void) { return theme; }

static const char *s_disk_dir(const char *id)
{
    check_id(id, "data_dir/assets_dir");
    /* A storage worker can run while the UI draws. Its call has no UI context. */
    if (!thread_lifetime && ctx != CTX_INIT)
        fail(K_API, "data_dir/assets_dir from %s (they touch the disk)", CTXNAME[ctx]);
    return NULL;
}

/* ---- core 1.2.3: the library, audio taps, threads ----------------------------------------- */

/* A small library in USB 1 ("Sets" folder holding "Peak"; "Warmup" at the top, under a parent
 * id the listing does not contain, which is how the core reports the top level); none in
 * USB 2. Peak's track list comes back cut (return 1), which a mod must still show.
 * Called on the mod's own thread: pure data, no harness state. */
static int s_lib_playlists(const char *id, int stick, int (*fn)(int, int, const char *, int, void *),
                           void *user)
{
    check_id(id, "lib_playlists");
    if (stick < 0 || stick > 1) fail(K_API, "lib_playlists stick %d (0 = USB 1, 1 = USB 2)", stick);
    if (stick != 0 || !fn) return -1;
    if (fn(1, 0, "Sets", 1, user)) return 0;
    if (fn(3, 77, "Warmup", 0, user)) return 0;
    fn(2, 1, "Peak", 0, user);
    return 0;
}

static int s_lib_tracks(const char *id, int stick, int playlist, int (*fn)(const az_track *, void *),
                        void *user)
{
    check_id(id, "lib_tracks");
    if (stick < 0 || stick > 1) fail(K_API, "lib_tracks stick %d (0 = USB 1, 1 = USB 2)", stick);
    static const struct {
        int pl;
        const char *title, *artist, *key;
        double bpm;
    } T[] = {
        { 2, "Opening Track", "Artist A", "8A", 128.0 },
        { 2, "Second Track", "Artist B", "9A", 126.5 },
        { 3, "Slow Start", "Artist C", "", 0.0 },
    };
    if (stick != 0 || !fn) return -1;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        if (playlist && T[i].pl != playlist) continue;
        az_track t = { sizeof t, (uint32_t)(10 + i), T[i].title, T[i].artist, "", T[i].key, "/media/usb/x.mp3",
                       T[i].bpm, 200.0 };
        if (fn(&t, user)) break;
    }
    return playlist == 2 ? 1 : 0;
}

/* Taps are recorded; the functional scenario plays blocks into them. */
#define MAX_TAPS 8
static struct {
    int source, frames;
    void (*fn)(const float *, int, void *);
    void *user;
} taps[MAX_TAPS];
static int ntaps;
static int keep_loaded;     /* a thread or tap holds the library: never unloaded, as on the deck */

static int audio_tap_valid(int source, int frames)
{
    int valid_source = source >= 0 && source <= 3;
    int valid_frames = frames >= 64 && frames <= 8192;
    if (!valid_source) fail(K_API, "audio_tap source %d (decks are 0..3)", source);
    if (!valid_frames) fail(K_API, "audio_tap frames %d (64..8192)", frames);
    return valid_source && valid_frames;
}

static int s_audio_tap(const char *id, int source, int frames, void (*fn)(const float *, int, void *),
                       void *user)
{
    check_id(id, "audio_tap");
    /* Taps outlive a reload and share the core's limit of four per mod. */
    if (!audio_tap_valid(source, frames) || !fn || ntaps >= 4) return -1;
    taps[ntaps].source = source;
    taps[ntaps].frames = frames;
    taps[ntaps].fn = fn;
    taps[ntaps].user = user;
    ntaps++;
    __atomic_store_n(&keep_loaded, 1, __ATOMIC_RELEASE);
    return 0;
}

/* ---- core 1.2.3: deck state and events, banners, confirm, post_ui -------------------------- */

static int s_deck_info(int deck, az_deck_info *out)
{
    lifetime_gate();
    int size = -1;
    if (out) memcpy(&size, out, sizeof size);
    if (size < (int)(offsetof(az_deck_info, loaded) + sizeof out->loaded)) {
        fail(K_API, "deck_info with size %d", size);
        return -1;
    }
    if (deck < 0 || deck > 3) {
        fail(K_API, "deck_info(%d): decks are 0..3", deck);
        return -1;
    }
    az_deck_info value = { 0 };
    value.size = size;
    pthread_mutex_lock(&dmu);
    value.loaded = D.loaded[deck];
    value.playing = D.loaded[deck] ? D.playing[deck] : 0;
    value.pad_mode = -1;
    value.bpm = D.loaded[deck] ? D.bpm[deck] : 0.0;
    value.len_s = -1;
    if (D.loaded[deck]) {
        snprintf(value.title, sizeof value.title, "%s", D.title[deck]);
        snprintf(value.artist, sizeof value.artist, "%s", D.artist[deck]);
    }
    pthread_mutex_unlock(&dmu);
    size_t bytes = (size_t)size < sizeof value ? (size_t)size : sizeof value;
    memcpy(out, &value, bytes);
    return 0;
}

static int s_deck_grid(int deck, double *beat, double *bar)
{
    lifetime_gate();
    if (deck < 0 || deck > 3) {
        fail(K_API, "deck_grid(%d): decks are 0..3", deck);
        return -1;
    }
    pthread_mutex_lock(&dmu);
    double ph = D.loaded[deck] ? D.phase[deck] : -1.0;
    pthread_mutex_unlock(&dmu);
    if (bar) *bar = -1.0;
    if (ph < 0) return -1;
    if (beat) *beat = ph;
    return 0;
}

static int s_view(void)
{
    lifetime_gate();
    return atomic_load_explicit(&D.view, memory_order_relaxed);
}

#define MAX_LISTEN 4
static struct {
    void (*fn)(int, int, void *);
    void *user;
} listeners[MAX_LISTEN];
static int nlisten;

static int s_on_deck_event(const char *id, void (*fn)(int, int, void *), void *user)
{
    check_id(id, "on_deck_event");
    if (ctx != CTX_INIT) {
        fail(K_API, "on_deck_event from %s", CTXNAME[ctx]);
        return -1;
    }
    if (!fn || nlisten >= MAX_LISTEN) return -1;
    listeners[nlisten].fn = fn;
    listeners[nlisten].user = user;
    nlisten++;
    return 0;
}

static void fire(int deck, int what)
{
    for (int i = 0; i < nlisten; i++) {
        ctx = CTX_UI;
        arm(1);
        listeners[i].fn(deck, what, listeners[i].user);
        arm(0);
        ctx = CTX_NONE;
    }
}

/* The message-side queue and the last received banner are separate from post_ui. */
#define BANNER_CAPACITY 64
#define BANNERS_PER_TICK 16
static char pending_banners[BANNER_CAPACITY][112];
static char banner_text[sizeof pending_banners[0]];
static unsigned banner_head, banner_tail;
static pthread_mutex_t banner_mu = PTHREAD_MUTEX_INITIALIZER;

static void s_banner(const char *id, const char *text, int ms)
{
    (void)ms; /* Scenario history records receipt; duration belongs to the firmware renderer. */
    check_id(id, "banner");
    if (!text || !*text) return;
    int dropped = 0;
    pthread_mutex_lock(&banner_mu);
    if (!mod_thread_stale()) {
        dropped = banner_tail - banner_head == BANNER_CAPACITY;
        if (!dropped)
            snprintf(pending_banners[banner_tail++ % BANNER_CAPACITY], sizeof banner_text, "%s", text);
    }
    pthread_mutex_unlock(&banner_mu);
    if (dropped) s_log(id, "banner dropped: too many requests waiting");
}

static void banner_message_tick(void)
{
    pthread_mutex_lock(&banner_mu);
    for (int i = 0; i < BANNERS_PER_TICK && banner_head != banner_tail; ++i)
        memcpy(banner_text, pending_banners[banner_head++ % BANNER_CAPACITY], sizeof banner_text);
    pthread_mutex_unlock(&banner_mu);
}

static void reset_banners(void)
{
    pthread_mutex_lock(&banner_mu);
    banner_head = banner_tail = 0;
    banner_text[0] = '\0';
    pthread_mutex_unlock(&banner_mu);
}

SCENARIO_API static const char *last_banner(void)
{
    static __thread char snapshot[sizeof banner_text];
    pthread_mutex_lock(&banner_mu);
    memcpy(snapshot, banner_text, sizeof snapshot);
    pthread_mutex_unlock(&banner_mu);
    return snapshot;
}

enum confirm_state { CONFIRM_IDLE,
                     CONFIRM_PENDING,
                     CONFIRM_SHOWN };
struct confirm_prompt {
    char title[48], text[240], yes[24];
};
static struct {
    enum confirm_state state;
    struct confirm_prompt prompt;
    int selected;
    void (*fn)(int, void *);
    void *user;
} Q;
static pthread_mutex_t confirm_mu = PTHREAD_MUTEX_INITIALIZER;

static int hs_mod_code(void *pointer);

static void confirm_text(const char *title, const char *text, const char *yes)
{
    struct confirm_prompt *prompt = &Q.prompt;
    snprintf(prompt->title, sizeof prompt->title, "%s", title && *title ? title : "Are you sure?");
    snprintf(prompt->text, sizeof prompt->text, "%s", text ? text : "");
    snprintf(prompt->yes, sizeof prompt->yes, "%s", yes && *yes ? yes : "OK");
}

static enum confirm_state confirm_snapshot(struct confirm_prompt *out)
{
    pthread_mutex_lock(&confirm_mu);
    enum confirm_state state = Q.state;
    if (out) *out = Q.prompt;
    pthread_mutex_unlock(&confirm_mu);
    return state;
}

static void reset_confirmation(void)
{
    pthread_mutex_lock(&confirm_mu);
    memset(&Q, 0, sizeof Q);
    pthread_mutex_unlock(&confirm_mu);
}

static void confirmation_tick(void)
{
    pthread_mutex_lock(&confirm_mu);
    if (Q.state == CONFIRM_PENDING) Q.state = CONFIRM_SHOWN;
    pthread_mutex_unlock(&confirm_mu);
}

static int s_confirm(const char *id, const char *title, const char *text, const char *yes,
                     void (*fn)(int, void *), void *user)
{
    /* The native bus refuses confirmation before reaching locking services. */
    if (ctx == CTX_FRAME || !check_id(id, "confirm")) return -1;
    if (ctx == CTX_NONE && !thread_lifetime) {
        fail(K_API, "confirm from %s", CTXNAME[ctx]);
        return -1;
    }
    if (!hs_mod_code((void *)fn)) {
        fail(K_API, "confirm without a callback in the mod");
        return -1;
    }
    pthread_mutex_lock(&confirm_mu);
    int accepted = Q.state == CONFIRM_IDLE && !mod_thread_stale();
    if (accepted) {
        confirm_text(title, text, yes);
        Q.fn = fn;
        Q.user = user;
        Q.state = CONFIRM_PENDING;
    }
    pthread_mutex_unlock(&confirm_mu);
    return accepted ? 0 : -1;
}

static void answer(int yes)
{
    if (thread_lifetime || ctx == CTX_FRAME) return;
    pthread_mutex_lock(&confirm_mu);
    if (Q.state != CONFIRM_SHOWN) {
        pthread_mutex_unlock(&confirm_mu);
        return;
    }
    void (*fn)(int, void *) = Q.fn;
    void *user = Q.user;
    memset(&Q, 0, sizeof Q);
    pthread_mutex_unlock(&confirm_mu);
    int previous = ctx;
    ctx = CTX_UI;
    arm(1);
    fn(!!yes, user);
    arm(0);
    ctx = previous;
}

/* post_ui: queued from any thread, run on the UI thread before the next tick. */
#define POSTQ 64
#define POST_PER_TICK 16
struct post_job {
    void (*fn)(void *);
    void *user;
};
static struct post_job postq[POSTQ];
static unsigned post_head, post_tail;
static pthread_mutex_t post_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(void *) mod_base;         /* the mod's load address, for "fn must be in your code" */

static int post_callback_owned(void (*fn)(void *))
{
    Dl_info di;
    return fn && dladdr((void *)fn, &di) && di.dli_fbase == mod_base;
}

static void s_post_ui(const char *id, void (*fn)(void *), void *user)
{
    check_id(id, "post_ui");
    int dropped = 0;
    pthread_mutex_lock(&post_mu);
    if (!post_callback_owned(fn)) {
        fail(K_API, "post_ui with a function outside the mod");
    } else if (!mod_thread_stale()) {
        dropped = post_tail - post_head == POSTQ;
        if (!dropped) postq[post_tail++ % POSTQ] = (struct post_job){ fn, user };
    }
    pthread_mutex_unlock(&post_mu);
    if (dropped) s_log(id, "post_ui dropped: too many requests waiting");
}

static int pop_post(struct post_job *job)
{
    pthread_mutex_lock(&post_mu);
    int ready = post_head != post_tail;
    if (ready) *job = postq[post_head++ % POSTQ];
    pthread_mutex_unlock(&post_mu);
    return ready;
}

static void drain_post(void)
{
    struct post_job job;
    int previous = ctx;
    for (int i = 0; i < POST_PER_TICK && pop_post(&job); i++) {
        ctx = CTX_UI;
        arm(1);
        job.fn(job.user);
        arm(0);
    }
    ctx = previous;
}

/* ---- core 1.2.3: surfaces, lines and images ------------------------------------------------- */

#define MAX_SURF 4
struct az_surface {
    az_surface_v1 d;
    az_rect r;
    int shown, placed, dirty;
};
static struct az_surface surfs[MAX_SURF];
static int nsurf, focus_surf = -1;

static int surf_index(az_surface *sp, const char *what)
{
    for (int i = 0; i < nsurf; i++)
        if (sp == &surfs[i]) return i;
    fail(K_API, "%s with a surface the core did not create", what);
    return -1;
}

static az_surface *s_surface_create(const char *id, const az_surface_v1 *d)
{
    check_id(id, "surface_create");
    if (ctx != CTX_INIT) {
        fail(K_API, "surface_create from %s", CTXNAME[ctx]);
        return NULL;
    }
    if (!d || d->size < (int)sizeof(az_surface_v1) || !d->on_paint || nsurf >= MAX_SURF) return NULL;
    memset(&surfs[nsurf], 0, sizeof surfs[nsurf]);
    surfs[nsurf].d = *d;
    return &surfs[nsurf++];
}

static int ui_ctx(const char *what)
{
    if (ctx == CTX_NONE || ctx == CTX_DRAW) {
        fail(K_API, "%s from %s", what, CTXNAME[ctx]);
        return 0;
    }
    return 1;
}

static void s_surface_place(az_surface *sp, az_rect r)
{
    int i = surf_index(sp, "surface_place");
    if (i < 0 || !ui_ctx("surface_place")) return;
    if (r.w <= 0 || r.h <= 0 || r.x < 0 || r.y < 0 || r.x + r.w > 1280 || r.y + r.h > 800)
        fail(K_API, "surface_place (%d,%d %dx%d) off the 1280x800 screen", r.x, r.y, r.w, r.h);
    surfs[i].r = r;
    surfs[i].placed = 1;
    surfs[i].dirty = 1;
}

static void s_surface_show(az_surface *sp, int on)
{
    int i = surf_index(sp, "surface_show");
    if (i < 0 || !ui_ctx("surface_show")) return;
    surfs[i].shown = on != 0;
    surfs[i].dirty = 1;
}

static void s_surface_redraw(az_surface *sp)
{
    int i = surf_index(sp, "surface_redraw");
    if (i < 0 || !ui_ctx("surface_redraw")) return;
    surfs[i].dirty = 1;
    s_request_redraw();                 /* counted like request_redraw: the same rate limit */
}

static int s_surface_focus(az_surface *sp, int on)
{
    int i = surf_index(sp, "surface_focus");
    if (i < 0 || !ui_ctx("surface_focus")) return 0;
    if (!on) {
        if (focus_surf == i) focus_surf = -1;
        return 1;
    }
    if (focus_surf >= 0 && focus_surf != i) return 0;
    focus_surf = i;
    return 1;
}

static void s_draw_line(az_draw *d, int x0, int y0, int x1, int y1, int width, uint32_t rgb)
{
    if (!in_draw(d, "draw_line")) return;
    check_rgb(rgb, "draw_line");
    if (width < 1 || width > 64) fail(K_API, "draw_line width %d", width);
    int h = width / 2;
    int lx = (x0 < x1 ? x0 : x1) - h, ly = (y0 < y1 ? y0 : y1) - h;
    int hx = (x0 > x1 ? x0 : x1) + width - h, hy = (y0 > y1 ? y0 : y1) + width - h;
    check_box("draw_line", lx, ly, hx - lx, hy - ly, NULL);
}

static int s_draw_image(az_draw *d, int x, int y, const unsigned char *rgba, int w, int h)
{
    if (!in_draw(d, "draw_image")) return -1;
    if (!rgba || w <= 0 || h <= 0 || w > 1280 || h > 800) {
        fail(K_API, "draw_image %dx%d", w, h);
        return -1;
    }
    for (int i = 0; i < w * h; i++) {
        const unsigned char *p = rgba + i * 4;
        if (p[0] > p[3] || p[1] > p[3] || p[2] > p[3]) {
            fail(K_API, "draw_image pixel %d is not premultiplied", i);
            break;
        }
    }
    check_box("draw_image", x, y, w, h, NULL);
    return 0;
}

struct mod_thread {
    void *(*fn)(void *);
    void *arg;
    int lifetime;
};

static void mod_thread_done(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&park_mu);
    if (mod_thread_stale()) nretiring--;
    else nthreads--;
    pthread_cond_broadcast(&park_cv);
    pthread_mutex_unlock(&park_mu);
}

static void *mod_thread_main(void *p)
{
    struct mod_thread t = *(struct mod_thread *)p;
    free(p);
    thread_lifetime = t.lifetime;
    void *result;
    pthread_cleanup_push(mod_thread_done, NULL);
    result = t.fn(t.arg);
    pthread_cleanup_pop(1);
    return result;
}

static int mod_thread_create(struct mod_thread *mt)
{
    pthread_t t;
    pthread_attr_t a;
    int rc = pthread_attr_init(&a);
    if (rc != 0) return rc;
    rc = pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (rc == 0) rc = pthread_create(&t, &a, mod_thread_main, mt);
    pthread_attr_destroy(&a);
    return rc;
}

static int mod_thread_spawn(struct mod_thread *mt)
{
    pthread_mutex_lock(&park_mu);
    int rc = -1;
    if (!mod_thread_stale() && nthreads < 4) {
        mt->lifetime = __atomic_load_n(&lifetime, __ATOMIC_RELAXED);
        nthreads++;
        rc = mod_thread_create(mt);
        if (rc != 0) nthreads--;
        else __atomic_store_n(&keep_loaded, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&park_mu);
    return rc;
}

static int s_thread_start(const char *id, const char *name, void *(*fn)(void *), void *arg)
{
    check_id(id, "thread_start");
    if (!name || !fn) return -1;
    struct mod_thread *mt = malloc(sizeof *mt);
    if (!mt) return -1;
    *mt = (struct mod_thread){ .fn = fn, .arg = arg };
    int rc = mod_thread_spawn(mt);
    if (rc != 0) free(mt);
    lifetime_gate();
    return rc == 0 ? 0 : -1;
}

/* End the previous lifetime's threads (see lifetime_gate). A thread that makes no core call
 * within 2 s keeps running; that is reported, and its accesses stay visible to the
 * sanitizers. */
static void end_lifetime(void)
{
    pthread_mutex_lock(&park_mu);
    nretiring += nthreads;
    nthreads = 0;
    __atomic_add_fetch(&lifetime, 1, __ATOMIC_ACQ_REL);
    for (int i = 0; i < 200 && nretiring; i++) {
        pthread_mutex_unlock(&park_mu);
        struct timespec ts = { 0, 10000000L };
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&park_mu);
    }
    if (nretiring)
        printf("  note: %d mod thread(s) made no core call in 2 s and still run\n", nretiring);
    pthread_mutex_unlock(&park_mu);
}

#include "track-data.h"
#include "track-timing.h"
#include "deck-status.h"
#include "beatport-login.h"

/* The host has no native player store. Keep the public service callable so a
 * mod can load its settings and gate native writes on command capabilities. */
static int ht_native_cues(int deck, az_native_cue_snapshot *out)
{
    if (deck < 0 || deck >= 4 || !out || ht_record_size(out) < AZ_NATIVE_CUE_SNAPSHOT_V1_SIZE) return AZ_INVALID;
    return AZ_UNSUPPORTED;
}

static int ht_command_target(int deck, uint64_t epoch, az_command_target_v1 *out)
{
    if (deck < 0 || deck >= 4 || !epoch || !out || ht_record_size(out) < sizeof *out) return AZ_INVALID;
    return AZ_UNSUPPORTED;
}

static const az_library_v1 HT_LIBRARY = {
    .abi = AZ_LIBRARY_ABI,
    .size = sizeof(az_library_v1),
    .lib_playlists = s_lib_playlists,
    .lib_tracks = s_lib_tracks,
    .track_resolve = ht_resolve,
    .track_request = ht_request,
    .track_acquire = ht_acquire,
    .track_release = ht_release,
    .track_cancel = ht_cancel,
    .data_event = ht_event,
    .time_to_beat = ht_time_to_beat,
    .beat_to_time = ht_beat_to_time,
    .time_interval = ht_interval,
    .waveform_request = ht_wave_request,
    .waveform_acquire = ht_wave_acquire,
    .on_data_event = ht_on_data_event,
};
static az_observation_v1 HT_OBSERVATION = { .abi = AZ_OBSERVATION_ABI, .size = sizeof HT_OBSERVATION, .data_capabilities = ht_caps, .deck_snapshot = ht_deck, .native_cues = ht_native_cues, .command_target = ht_command_target, .on_deck_status = hs_subscribe, .deck_status_release = hs_release };
static az_commands_v1 HT_COMMANDS = { .abi = AZ_COMMANDS_ABI, .size = sizeof HT_COMMANDS, .command_submit = ht_command, .command_poll = ht_command_poll, .command_cancel = ht_command_cancel, .command_release = ht_command_release, .on_command_complete = ht_on_command_complete, .command_submit_async = ht_command_submit_async, .command_acknowledge = ht_command_acknowledge };
static const az_library_v1 *ht_library_service(uint32_t abi)
{
    return abi == AZ_LIBRARY_ABI ? &HT_LIBRARY : NULL;
}
static const az_observation_v1 *ht_observation_service(uint32_t abi)
{
    return abi == AZ_OBSERVATION_ABI ? &HT_OBSERVATION : NULL;
}

static const az_commands_v1 *ht_command_service(uint32_t abi)
{
    return abi == AZ_COMMANDS_ABI ? &HT_COMMANDS : NULL;
}

static const az_core_v1 CORE = {
    .abi = AZ_MOD_ABI,
    .size = sizeof(az_core_v1),
    .deck_for_ds = s_deck_for,
    .deck_for_modeobj = s_deck_for,
    .claim_hook = s_claim_hook,
    .cfg_get = s_cfg_get,
    .cfg_set = s_cfg_set,
    .log = s_log,
    .fw_tag = s_fw_tag,
    .register_screen = s_register_screen,
    .register_row = s_register_row,
    .draw_header = s_draw_header,
    .draw_text = s_draw_text,
    .fill_rect = s_fill_rect,
    .draw_rect = s_draw_rect,
    .draw_checkbox = s_draw_checkbox,
    .color = s_color,
    .row_height = s_row_height,
    .text_width = s_text_width,
    .request_redraw = s_request_redraw,
    .deck_count = s_deck_count,
    .deck_loaded = s_deck_loaded,
    .deck_bpm = s_deck_bpm,
    .deck_title = s_deck_title,
    .ui_theme = s_ui_theme,
    .cfg_get_str = s_cfg_get_str,
    .cfg_set_str = s_cfg_set_str,
    .data_dir = s_disk_dir,
    .assets_dir = s_disk_dir,
    .thread_start = s_thread_start,
    .lib_playlists = s_lib_playlists,
    .lib_tracks = s_lib_tracks,
    .audio_tap = s_audio_tap,
    .view = s_view,
    .surface_create = s_surface_create,
    .surface_place = s_surface_place,
    .surface_show = s_surface_show,
    .surface_redraw = s_surface_redraw,
    .surface_focus = s_surface_focus,
    .draw_image = s_draw_image,
    .draw_line = s_draw_line,
    .deck_info = s_deck_info,
    .deck_grid = s_deck_grid,
    .on_deck_event = s_on_deck_event,
    .banner = s_banner,
    .confirm = s_confirm,
    .post_ui = s_post_ui,
    .library_service = ht_library_service,
    .observation_service = ht_observation_service,
    .command_service = ht_command_service,
    .beatport_login_service = hb_service,
};

/* ---- loading and calling the mod ---------------------------------------------------------- */

static const char *mod_path;
static void *handle;
static const az_mod_v1 *mod;

static void reset_mod_services(void)
{
    end_lifetime();
    reset_banners();
    reset_confirmation();
    pthread_mutex_lock(&post_mu);
    post_head = post_tail = 0;
    pthread_mutex_unlock(&post_mu);
    hs_reset();
    hb_configured = 0;
    if (handle && !__atomic_load_n(&keep_loaded, __ATOMIC_ACQUIRE))
        dlclose(handle);   /* the core never unloads a mod with a thread or tap */
    pthread_mutex_lock(&ht_mu);
    memset(ht_slots, 0, sizeof ht_slots);
    ht_data_fn = NULL;
    ht_command_fn = NULL;
    ht_data_user = ht_command_user = NULL;
    ht_sequence = ht_after = 0;
    pthread_mutex_unlock(&ht_mu);
}
static int mod_descriptor_valid(const az_mod_v1 *value)
{
    return value && value->abi == AZ_MOD_ABI && value->size >= (int)(offsetof(az_mod_v1, on_frame) + sizeof value->on_frame) && value->init;
}
static int mod_tags_valid(const az_mod_v1 *value)
{
    return value->fw_tags && value->fw_tags[0] && !strcmp(value->fw_tags[0], "any") && !value->fw_tags[1];
}
static int load_descriptor(void)
{
    const az_mod_v1 *(*entry)(void) = (const az_mod_v1 *(*)(void))dlsym(handle, "az_mod_v1_entry");
    if (!entry) {
        fail(K_INIT, "no az_mod_v1_entry");
        return 0;
    }
    mod = entry();
    if (!mod_descriptor_valid(mod)) {
        fail(K_INIT, "bad descriptor");
        return 0;
    }
    if (!mod->id || strcmp(mod->id, mod_id) != 0) {
        fail(K_INIT, "descriptor id is not %s", mod_id);
        return 0;
    }
    if (!mod_tags_valid(mod)) fail(K_INIT, "fw_tags is not { \"any\", NULL }");
    Dl_info di;
    pthread_mutex_lock(&post_mu);
    mod_base = dladdr((void *)entry, &di) ? di.dli_fbase : NULL;
    pthread_mutex_unlock(&post_mu);
    return 1;
}
static int no_mod_registrations(void)
{
    return screens_registered == 0 && nsurf == 0 && nlisten == 0 && !ht_data_fn && !ht_command_fn && !hs_count();
}
static int check_mod_registrations(void)
{
    if (screens_registered > 1 || (screens_registered == 1 && !screen) || no_mod_registrations()) {
        fail(K_INIT, "init registered %d screens, %d surfaces, %d deck-event listeners", screens_registered, nsurf, nlisten);
        return 0;
    }
    return 1;
}
static int initialize_mod(void)
{
    screen = NULL;
    screens_registered = 0;
    nsurf = nlisten = 0;
    focus_surf = -1;
    ctx = CTX_INIT;
    int rc = mod->init(&CORE);
    ctx = CTX_NONE;
    if (rc != 0) {
        memset(hs_listeners, 0, sizeof hs_listeners);
        fail(K_INIT, "init returned %d", rc);
        return 0;
    }
    return check_mod_registrations();
}
static int load_mod(void)
{
    reset_mod_services();
    handle = dlopen(mod_path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        fail(K_INIT, "dlopen: %s", dlerror());
        return 0;
    }
    if (!load_descriptor()) return 0;
    return initialize_mod();
}

static void call_tick(void)
{
    confirmation_tick();
    hb_advance();
    drain_post();                       /* post_ui callbacks run on the UI thread, before tick */
    ht_callbacks();
    hs_drain();
    if (!mod->tick) return;
    ctx = CTX_TICK;
    arm(1);
    mod->tick();
    arm(0);
    ctx = CTX_NONE;
}

static int surface_visible(const struct az_surface *surface)
{
    int view = s_view();
    unsigned active = AZ_VIEW_BIT(view);
    if (view == AZ_VIEW_DECK && s_deck_count() == 2) active |= AZ_VIEW_TWO_DECKS;
    return surface->shown && (surface->d.views & active);
}

/* Paint every surface that is shown on the current screen, as the core does when one is due. */
static void paint_surfaces(int force)
{
    frame_n = 0;
    for (int i = 0; i < nsurf; i++) {
        struct az_surface *sp = &surfs[i];
        if (!surface_visible(sp) || !sp->placed) continue;
        if (!sp->dirty && !force) continue;
        sp->dirty = 0;
        cur_area = sp->r;
        cur_d = &draw_ctx;
        ctx = CTX_DRAW;
        arm(1);
        sp->d.on_paint(cur_d, sp->r, sp->d.user);
        arm(0);
        ctx = CTX_NONE;
        cur_d = NULL;
    }
    redraw_pending = 0;
}

static int surface_input(int i, int kind, int dir, int x, int y)
{
    struct az_surface *sp = &surfs[i];
    if (!sp->d.on_input) return 0;
    az_event ev = { kind, dir, x, y };
    ctx = CTX_INPUT;
    arm(1);
    int r = sp->d.on_input(&ev, sp->d.user);
    arm(0);
    ctx = CTX_NONE;
    return r;
}

static void call_draw(az_rect area, int row)
{
    if (!screen) {
        paint_surfaces(1);
        return;
    }
    cur_area = area;
    cur_row = row;
    cur_d = &draw_ctx;
    frame_n = 0;
    redraw_pending = 0;
    ctx = CTX_DRAW;
    arm(1);
    screen->on_draw(cur_d, area, screen->user);
    arm(0);
    ctx = CTX_NONE;
    cur_d = NULL;
}

static int point_in_rect(az_rect r, int x, int y)
{
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

static int confirmation_tap(int x, int y)
{
    /* Button positions on the core's default 1280 by 800 overlay. */
    static const az_rect buttons[] = { { 510, 493, 200, 52 }, { 730, 493, 200, 52 } };
    for (int i = 0; i < 2; ++i)
        if (point_in_rect(buttons[i], x, y)) return i;
    return -1;
}

static int confirmation_choice(int kind, int dir, int x, int y)
{
    switch (kind) {
    case AZ_EV_BACK: return 0;
    case AZ_EV_CLICK: return Q.selected;
    case AZ_EV_KNOB:
        Q.selected = dir >= 0;
        return -1;
    case AZ_EV_TAP: return confirmation_tap(x, y);
    default: return -1;
    }
}

static int confirmation_input(int kind, int dir, int x, int y)
{
    pthread_mutex_lock(&confirm_mu);
    int shown = Q.state == CONFIRM_SHOWN;
    int choice = shown ? confirmation_choice(kind, dir, x, y) : -1;
    pthread_mutex_unlock(&confirm_mu);
    if (choice >= 0) answer(choice);
    return shown;
}

static int surface_target(int kind, int x, int y)
{
    for (int i = 0; i < nsurf; i++) {
        int on = surface_visible(&surfs[i]);
        if (kind == AZ_EV_TAP && on && point_in_rect(surfs[i].r, x, y)) return i;
        if (kind != AZ_EV_TAP && focus_surf == i) return i;
    }
    return -1;
}
static int call_input(int kind, int dir, int x, int y)
{
    if (confirmation_input(kind, dir, x, y)) return 1;
    if (!screen) {
        int target = surface_target(kind, x, y);
        return target < 0 ? 0 : surface_input(target, kind, dir, x, y);
    }
    az_event ev = { kind, dir, x, y };
    ctx = CTX_INPUT;
    arm(1);
    int r = screen->on_input ? screen->on_input(&ev, screen->user) : 0;
    arm(0);
    ctx = CTX_NONE;
    return r;
}

static void call_enter(void)
{
    if (!screen || !screen->on_enter) return;
    ctx = CTX_ENTER;
    arm(1);
    screen->on_enter(screen->user);
    arm(0);
    ctx = CTX_NONE;
}

/* ---- soaks ------------------------------------------------------------------------------- */

static unsigned rng = 12345;
static unsigned rnd(void)
{
    rng = rng * 1103515245u + 12345u;
    return (rng >> 8) & 0xFFFFFF;
}
static int chance(int n) { return rnd() % (unsigned)n == 0; }

static const char *const TITLES[] = {
    "Daft Punk - One More Time",
    "Ünïcødé Tïtlé – Ünïcødé Tïtlé – Ünïcødé Tïtlé – Ünïcødé Tïtlé – Ünïcødé Tïtlé",
    "",
    "a",
    "tab\there and\nnewline \x7f and \x01 control",
    "\xff\xfe invalid UTF-8 \xc3",
    "日本語のトラック名 日本語のトラック名 日本語のトラック名",
};

static void random_title(int deck, int weird)
{
    if (weird && chance(3)) {
        int n = 300 + (int)(rnd() % 99);        /* longer than any buffer a mod should keep */
        for (int i = 0; i < n; i++) D.title[deck][i] = (char)('A' + i % 26);
        D.title[deck][n] = '\0';
        return;
    }
    snprintf(D.title[deck], sizeof D.title[deck], "%s",
             TITLES[rnd() % (weird ? 7u : 2u)]);
}

static double random_bpm(int weird)
{
    if (weird) {
        switch (rnd() % 8) {
        case 0: return 0.0;
        case 1: return NAN;
        case 2: return INFINITY;
        case 3: return -120.0;
        case 4: return 1e12;
        case 5: return 999.995;
        default: break;
        }
    }
    return 60.0 + (rnd() % 12000) / 100.0;
}

struct soak {
    const char *name;
    az_rect area;
    int row;
    int ticks;
    int inputs;
    int weird;
    int bpm_drift;          /* nudge every loaded deck's BPM every tick (a moving pitch fader) */
};

static int soak_load(int deck, int weird)
{
    D.loaded[deck] = !D.loaded[deck];
    D.playing[deck] = 0;
    if (D.loaded[deck]) {
        random_title(deck, weird);
        snprintf(D.artist[deck], sizeof D.artist[deck], "%s", chance(2) ? "Artist" : "");
        D.bpm[deck] = random_bpm(weird);
        return AZ_DECK_LOADED;
    }
    D.title[deck][0] = '\0';
    D.artist[deck][0] = '\0';
    D.bpm[deck] = 0.0;
    return AZ_DECK_EJECTED;
}
static int soak_playback(int deck, int weird)
{
    if (chance(90)) return soak_load(deck, weird);
    if (D.loaded[deck] && chance(60)) {
        D.playing[deck] = !D.playing[deck];
        return D.playing[deck] ? AZ_DECK_PLAY : AZ_DECK_STOP;
    }
    return 0;
}
static void soak_deck_clock(const struct soak *s, int deck, int t)
{
    if (D.loaded[deck] && s->bpm_drift) D.bpm[deck] += 0.013;
    if (D.loaded[deck] && s->weird && chance(40)) D.bpm[deck] = random_bpm(1);
    D.phase[deck] = D.loaded[deck] ? (t % 16) / 16.0 : -1.0;
}
static void soak_decks(const struct soak *s, int t)
{
    int events[4] = { 0 };
    pthread_mutex_lock(&dmu);
    if (t % 120 == 60) atomic_store_explicit(&D.view, (int)(rnd() % 6), memory_order_relaxed);
    for (int deck = 0; deck < 4; deck++) {
        events[deck] = soak_playback(deck, s->weird);
        soak_deck_clock(s, deck, t);
    }
    pthread_mutex_unlock(&dmu);
    for (int deck = 0; deck < 4; deck++)
        if (events[deck]) {
            hs_deck_changed((unsigned)deck, events[deck]);
            fire(deck, events[deck]);
        }
}
static void soak_environment(const struct soak *s, int t)
{
    advance(TICK_NS);
    if (t == s->ticks / 2) atomic_fetch_add_explicit(&wall_ns, (s->weird ? -600 : 3600) * NS, memory_order_relaxed);
    if (t % 300 == 150) D.count = s->weird && chance(2) ? (int)(rnd() % 9) - 1 : (D.count == 4 ? 2 : 4);
    if (t % 200 == 100) theme = theme == 1 ? 2 + (int)(rnd() % 4) : 1;
}
static void soak_long_press(int x, int y)
{
    if (confirmation_input(AZ_EV_LONG, 0, x, y)) return;
    for (int i = 0; i < nsurf; i++)
        if (surfs[i].shown && point_in_rect(surfs[i].r, x, y)) surface_input(i, AZ_EV_LONG, 0, x, y);
}
static int soak_surface_press(int *x, int *y)
{
    if (screen || !nsurf || !chance(2)) return 0;
    az_rect sr = surfs[rnd() % (unsigned)nsurf].r;
    *x = sr.x + (int)(rnd() % (unsigned)(sr.w > 0 ? sr.w : 1));
    *y = sr.y + (int)(rnd() % (unsigned)(sr.h > 0 ? sr.h : 1));
    if (!chance(4)) return 0;
    soak_long_press(*x, *y);
    return 1;
}
static int soak_input_kind(unsigned k, int x, int y)
{
    if (k < 8) return call_input(AZ_EV_KNOB, chance(2) ? -1 : 1, 0, 0);
    if (k < 11) return call_input(AZ_EV_CLICK, 0, 0, 0);
    if (k < 17) return call_input(AZ_EV_TAP, 0, x, y);
    if (k < 19) return call_input(AZ_EV_BACK, 0, 0, 0);
    return call_input(99, 7, x, y);
}
static void soak_input(const struct soak *s, int *active)
{
    if (!*active || !s->inputs || !chance(5)) return;
    int x = s->area.x - 50 + (int)(rnd() % (unsigned)(s->area.w + 100));
    int y = s->area.y - 50 + (int)(rnd() % (unsigned)(s->area.h + 100));
    unsigned k = rnd() % 20;
    if (soak_surface_press(&x, &y)) return;
    int r = soak_input_kind(k, x, y);
    if (k >= 17 && k < 19 && r == 0) *active = 0;
}
static void soak_paint(const struct soak *s, int t, int *active, int *away)
{
    if (!screen) paint_surfaces(t % 15 == 0);
    else if (*active && (redraw_pending || t % 15 == 0)) call_draw(s->area, s->row);
    if (!*active && ++*away > 30) {
        *active = 1;
        *away = 0;
        call_enter();
    }
}
static unsigned long log_snapshot(char (*last)[sizeof last_log])
{
    pthread_mutex_lock(&log_mu);
    unsigned long lines = log_lines;
    if (last) memcpy(*last, last_log, sizeof *last);
    pthread_mutex_unlock(&log_mu);
    return lines;
}

static void soak_report(const struct soak *s, double max_rate, unsigned long r0, unsigned long l0)
{
    double secs = s->ticks * (double)TICK_NS / NS;
    char last[sizeof last_log];
    unsigned long redraws = redraw_tick - r0, logs = log_snapshot(&last) - l0;
    double limit = max_rate * secs + secs / 60.0 + 3.0;
    if (redraws > limit)
        fail(K_REDRAW, "%s: %lu redraws from tick in %.0f s (limit %.0f)", s->name, redraws, secs, limit);
    if (logs > 30) fail(K_LOG, "%s: %lu log lines in %d ticks (last: %s)", s->name, logs, s->ticks, last);
    printf("  soak %-10s %4d ticks  %4lu redraws from tick  %3lu log lines\n", s->name, s->ticks, redraws, logs);
}
static void soak(const struct soak *s, double max_rate)
{
    unsigned long r0 = redraw_tick, l0 = log_snapshot(NULL);
    int active = 1, away = 0;
    call_enter();
    for (int t = 0; t < s->ticks; t++) {
        soak_environment(s, t);
        soak_decks(s, t);
        if (confirm_snapshot(NULL) == CONFIRM_SHOWN && chance(20)) answer(chance(2));
        call_tick();
        soak_paint(s, t, &active, &away);
        soak_input(s, &active);
    }
    soak_report(s, max_rate, r0, l0);
}

/* ---- for a mod's functional scenarios ----------------------------------------------------- */

SCENARIO_API static int frame_has(const char *s)
{
    for (int i = 0; i < frame_n; i++)
        if (strstr(frame[i], s)) return 1;
    return 0;
}

SCENARIO_API static void expect(int ok, const char *what)
{
    printf("    %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fail(K_FUNC, "%s", what);
}

SCENARIO_API static const az_rect FULL = { 0, 0, 1280, 800 };

SCENARIO_API static void ticks(int n)
{
    for (int i = 0; i < n; i++) {
        advance(TICK_NS);
        call_tick();
    }
}

static void reset_world(void)
{
    pthread_mutex_lock(&dmu);
    memset(&D, 0, sizeof D);
    for (int d = 0; d < 4; d++) D.phase[d] = -1.0;
    pthread_mutex_unlock(&dmu);
    reset_banners();
    D.count = 2;
    pthread_mutex_lock(&cfg_mu);
    ncfg_i = ncfg_s = 0;
    pthread_mutex_unlock(&cfg_mu);
    atomic_store_explicit(&mono_ns, 5000 * NS + NS / 2, memory_order_relaxed);
    atomic_store_explicit(&wall_ns, T0_WALL * NS + NS / 2, memory_order_relaxed);
    theme = 2;
}

SCENARIO_API static void dump_frame(void)
{
    for (int i = 0; i < frame_n; i++) printf("      | %s\n", frame[i]);
}

/* A mod's own scenarios come from the file named by AZ_HARNESS_SCENARIOS, compiled into
 * this one (-DAZ_HARNESS_SCENARIOS='"path/scenarios.c"'), so they can use every helper above.
 * It defines harness_scenarios(id): run the scenarios for that mod id and return 1, or
 * return 0 when it has none (functional then prints NOT-MEASURED). */
#ifdef AZ_HARNESS_SCENARIOS
#include AZ_HARNESS_SCENARIOS
#else
static int harness_scenarios(const char *id)
{
    (void)id;
    return 0;
}
#endif

/* ---- main --------------------------------------------------------------------------------- */

static void report_io_counts(void)
{
    if (azt_counts) {
        unsigned long io, alloc;
        const char *io_name, *alloc_name;
        azt_counts(&io, &alloc, &io_name, &alloc_name);
        if (io) fail(K_IO, "%lu calls, the first %s()", io, io_name);
        if (alloc) fail(K_ALLOC, "%lu calls, the first %s()", alloc, alloc_name);
    }
}
static int harness_report(void)
{
    report_io_counts();
    int ok = 1;
    pthread_mutex_lock(&fail_mu);
    for (int k = 0; k < NK; k++) {
        /* A scenario can report no cases after recording a failed expectation. */
        if (!kmeasured[k] && !kfails[k]) {
            printf("CHECK %s NOT-MEASURED\n", KNAME[k]);
            continue;
        }
        printf("CHECK %s %s %s\n", KNAME[k], kfails[k] ? "FAIL" : "PASS", kfails[k] ? kfirst[k] : "");
        if (kfails[k]) ok = 0;
    }
    pthread_mutex_unlock(&fail_mu);
    return ok ? 0 : 1;
}
static void measure_checks(int functional)
{
    azt_arm = (void (*)(int))dlsym(RTLD_DEFAULT, "azt_arm");
    azt_counts = (void (*)(unsigned long *, unsigned long *, const char **, const char **))
        dlsym(RTLD_DEFAULT, "azt_counts");
    kmeasured[K_IO] = kmeasured[K_ALLOC] = azt_counts != NULL;
    for (int k = 0; k < NK; k++)
        if (k != K_IO && k != K_ALLOC) kmeasured[k] = 1;
    kmeasured[K_FUNC] = functional;
}
static int run(double max_rate, int functional)
{
    measure_checks(functional);

    static const struct soak SOAKS[] = {
        { "full", { 0, 0, 1280, 800 }, 60, 1000, 1, 0, 0 },
        { "odd", { 37, 91, 800, 480 }, 48, 1000, 1, 1, 0 },
        { "small", { 0, 0, 320, 200 }, 40, 1000, 1, 0, 0 },
        { "tiny", { 5, 5, 120, 60 }, 24, 1000, 1, 1, 0 },
        { "huge-rows", { 0, 0, 1280, 800 }, 200, 1000, 1, 0, 0 },
        { "drift", { 0, 0, 1280, 800 }, 60, 1000, 0, 0, 1 },
    };
    reset_world();
    D.count = 4;
    if (!load_mod()) goto report;
    hs_scenario();
    for (size_t i = 0; i < sizeof SOAKS / sizeof SOAKS[0]; i++) {
        rng = 1000u + (unsigned)i;
        soak(&SOAKS[i], max_rate);
        if (i == 2) {                           /* a reload in the middle, settings kept */
            advance(20 * NS);
            if (!load_mod()) goto report;
        }
    }
    if (functional) {
        if (!harness_scenarios(mod_id)) kmeasured[K_FUNC] = 0;
    }

report:
    return harness_report();
}

static int wait_for_child(pid_t pid)
{
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        perror("waitpid");
        return -1;
    }
    return status;
}

static int report_child(int st, int completed)
{
    if (st < 0) return 2;
    if (WIFSIGNALED(st)) {
        printf("CHECK no-crash FAIL killed by signal %d\n", WTERMSIG(st));
        return 1;
    }
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : 2;
    if (code > 1 || !completed) {
        printf("CHECK no-crash FAIL exit status %d%s\n", code,
               completed ? "" : " before completing checks");
        return 1;
    }
    printf("CHECK no-crash PASS\n");
    return code;
}

static int run_in_child(double max_rate, int functional)
{
    /* A mod can itself exit with either normal report status. Only the harness
     * sets this flag after finishing its report, and the parent reads it after waitpid. */
    void *shared = mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    volatile int *completed = shared;
    pid_t pid = fork();
    if (pid == 0) {
        int code = run(max_rate, functional);
        *completed = 1;
        _exit(code);
    }
    int result = 2;
    if (pid < 0) {
        perror("fork");
    } else {
        int status = wait_for_child(pid);
        result = report_child(status, *completed);
    }
    munmap(shared, sizeof(int));
    return result;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s MOD.so ID MAX_REDRAWS_PER_SEC [--functional]\n", argv[0]);
        return 2;
    }
    mod_path = argv[1];
    mod_id = argv[2];
    double max_rate = atof(argv[3]);
    int functional = argc > 4 && !strcmp(argv[4], "--functional");

    setvbuf(stdout, NULL, _IONBF, 0);
    return run_in_child(max_rate, functional);
}
