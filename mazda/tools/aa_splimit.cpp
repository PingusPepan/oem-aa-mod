// SPDX-License-Identifier: AGPL-3.0-or-later
//
// aa_splimit - read the posted speed limit off the Android Auto screen.
//
// The AA protocol does not carry the speed limit; the navigation app draws it
// into the projected video, which is shown on the /dev/fb1 overlay (UYVY,
// multi-page). This program reads the sign from there and sends the number to
// libpatch-blmjciaapa on the nav16 socket (on change, plus a periodic
// repeat). Unit, HUD output and TSR handling are done in the shim.
//
// Configured in libpatch.conf: aa_speed_limit = false exits at once;
// aa_speed_limit_flavors lists the flavours to try first, in order; every
// other installed flavour follows, by the priority in its flavor.conf.
//
// Kept light:
//   * runs at SCHED_IDLE, and only while the overlay is shown with AA on it;
//   * copies one small window around the sign per tick and skips the work if
//     it is unchanged; the wider search runs only while the sign is lost;
//   * backs off the poll interval if its own CPU share exceeds a cap.
//
// A flavour (<data>/<flavour>/flavor.conf + digit templates) describes one
// app's signs. Per sign: locate (tracked position, anchors, band search) ->
// outline check (red ring or black frame, white interior) -> digits (Otsu,
// column spans, pitch split, per-digit NCC) -> value rule -> debounce.
// Flavour geometry is scaled to the density and pixel aspect ratio the phone
// draws at, from the AA attribute XML jciAAPA loads: read once at start, and
// again on SIGHUP.
//
// Logs to the running log through syslog. LOG_LEVEL gates the lines at build
// time as in the shims: a release build logs errors only.
//
// Build: `make tools`. Usage: docs/speed_limit.md.

#include "../patches/common/aa_nav16_msg.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <syslog.h>
#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>

namespace {
void log_line(char level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
}
#define LOG_EMIT(tag, fmt, ...) log_line(tag[0], fmt, ##__VA_ARGS__)
#include "../patches/common/log.h"
#include "../patches/common/config.h"

#ifndef SCHED_IDLE
#define SCHED_IDLE 5
#endif

// i.MX framebuffer ioctl: blank state (FB_BLANK_UNBLANK while shown).
#ifndef MXCFB_GET_FB_BLANK
#define MXCFB_GET_FB_BLANK _IOR('F', 0x2B, uint32_t)
#endif

namespace {

// ---- limits and timing ----------------------------------------------------

const int kMaxSigns     = 8;
const int kMaxAnchors   = 8;
const int kMaxTpl       = 128;
const int kMaxWin       = 128;   // sign window side (px)
const int kWinMargin    = 12;    // window = sign size + this, centred on the sign (at kRefDensity)
const int kMaxDigits    = 3;
const int kDW           = 12;    // normalised digit patch
const int kDH           = 20;
const int kMaxCand      = 4;     // band-search candidates verified per tick

const int    kIntervalMs    = 500;     // poll period while AA is shown
const int    kHiddenPollMs  = 2000;    // ... while it is not
const int    kMaxIntervalMs = 4000;    // slowest poll the CPU cap backs off to
const double kMaxCpuPct     = 1.0;     // own CPU share (10 s window) that slows polling
const int    kSearchEvery   = 3;       // band search every N ticks while no sign, up to 4N
const int    kCommitReads   = 2;       // equal reads before a value is committed
const int    kConfirmMs     = 150;     // a new value's confirming read comes this soon
const int    kClearMs       = 4000;    // no sign this long clears the value
const int    kHoldMs        = 15000;   // sign shown but unreadable this long clears it
const int    kRepeatMs      = AA_SPLIMIT_REPEAT_S * 1000;   // the limit is re-sent this often
const int    kStatsMs       = 300000;  // CPU statistics this often (debug log)
const int    kGateInset     = 4;       // app-bar strip sampled this far from the edge
const int    kCieloInset    = 10;      // ... the cielo floating app bar, this far
const int    kCieloCornerPx = 1;       // cielo: masked screen corner sampled this far in
const int    kCieloDarkMax  = 50;      // cielo app bar / corner luma: dark at or below
const int    kCieloLightMin = 215;     // ... light at or above, with neutral chroma:
const int    kCieloChroma   = 10;      // |U - 128| and |V - 128| at most
const int    kHarvestMax    = 100;     // --harvest: signs saved at most
const int    kHarvestGapMs  = 10000;   // ... unreadable ones at most this often
const int    kSnapEveryMs   = 30000;   // --snap: a frame this often
const int    kSnapMax       = 20;      // ... at most

const char kFbDev[]    = "/dev/fb1";
const char kConfPath[] = "/data_persist/oem-aa-mod/libpatch.conf";
const char kDataDir[]  = "/data_persist/oem-aa-mod/speed_limit";
const int  kRawW = 800, kRawH = 480;  // --raw frame size (the overlay's)

// The AA attribute XML jciAAPA hands to the AA stack: the pure one when it
// runs with "new_hw" (sm_WCP.conf on a WCP board, or the blmjciaapa shim with
// wireless = true), else the _UCP one. Its 800x480 <resolution> gives the
// density and pixel aspect ratio the phone draws at.
const char kXmlPure[] = "/etc/aap_system_attributes.xml";
const char kXmlUcp[]  = "/etc/aap_system_attributes_UCP.xml";
// The board-type inputs the boot script reads: both readable as 0/1 and
// either at 1 is a WCP board, which boots sm_WCP.conf.
const char kGpioWcp1[] = "/sys/class/gpio/DI_TP1056/value";
const char kGpioWcp2[] = "/sys/class/gpio/DI_TP1029/value";
// What every flavor.conf and the gate insets are measured at: the shipped
// XMLs' density and par (x 10^4), on the 800x480 screen.
const int  kRefDensity = 141, kRefPar = 10670;
const int  kRefW = 800, kRefH = 480;

// ---- small utils ----------------------------------------------------------

uint64_t now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000u + ts.tv_nsec / 1000000;
}

// CPU time this process has used, in microseconds. Unlike wall time it does
// not include waiting for the CPU, which at SCHED_IDLE can be long.
uint64_t cpu_us() {
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000u + ts.tv_nsec / 1000;
}

volatile sig_atomic_t g_stop = 0;
volatile sig_atomic_t g_reload = 0;   // SIGHUP: read the AA density again

void on_signal(int) { g_stop = 1; }
void on_hup(int) { g_reload = 1; }

inline int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

inline uint8_t luma(uint8_t r, uint8_t g, uint8_t b) {
    return static_cast<uint8_t>((r * 19595u + g * 38470u + b * 7471u + 0x8000u) >> 16);
}

// HSV in the PIL convention: H, S, V all 0..255, red at H=0 wrapping at 255.
inline void rgb2hsv(int r, int g, int b, int *h, int *s, int *v) {
    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    *v = mx;
    if (mx == mn) { *h = 0; *s = 0; return; }
    int d = mx - mn;
    *s = d * 255 / mx;
    int hh;
    if (mx == r)      hh = (g - b) * 255 / (6 * d);
    else if (mx == g) hh = 85 + (b - r) * 255 / (6 * d);
    else              hh = 170 + (r - g) * 255 / (6 * d);
    if (hh < 0) hh += 255;
    *h = hh;
}

// ---- frame source ---------------------------------------------------------
//
// fb mode maps the overlay; raw mode reads one UYVY frame from a file
// (host testing).

struct Source {
    int      fd     = -1;
    uint8_t *base   = nullptr;
    size_t   size   = 0;
    int      w = 0, h = 0, stride = 0;
    unsigned long mem = 0;        // physical start of the buffer, to spot a reallocation
    size_t   page   = 0;          // byte offset of the displayed page
    uint32_t yoff   = 0;
    bool     is_fb  = false;
    uint64_t flips  = 0;          // displayed-page changes seen
};

// Map the overlay as it is now; false while it is not a usable 16 bpp
// overlay (retried every tick, logged once per failure streak).
bool src_map(Source *s) {
    static bool failing = false;
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    const bool got = ioctl(s->fd, FBIOGET_VSCREENINFO, &v) == 0 && ioctl(s->fd, FBIOGET_FSCREENINFO, &f) == 0;
    const bool usable = got && v.bits_per_pixel == 16 && v.xres >= 64 && v.yres >= 64 &&
                        f.line_length >= v.xres * 2 &&
                        f.smem_len >= static_cast<size_t>(v.yres) * f.line_length;
    void *m = usable ? mmap(nullptr, f.smem_len, PROT_READ, MAP_SHARED, s->fd, 0) : MAP_FAILED;
    if (m == MAP_FAILED) {
        if (!failing) {
            if (!got) LOGD("%s: FBIOGET: %s", kFbDev, strerror(errno));
            else LOGD("%s: %ux%u bpp %u stride %u, %u bytes: not usable yet", kFbDev, v.xres, v.yres,
                      v.bits_per_pixel, f.line_length, f.smem_len);
        }
        failing = true;
        return false;
    }
    failing = false;
    s->base = static_cast<uint8_t *>(m);
    s->size = f.smem_len;
    s->w = v.xres; s->h = v.yres; s->stride = f.line_length;
    s->mem = f.smem_start;
    s->yoff = v.yoffset;
    s->page = 0;
    LOGD("%s: %dx%d stride %d, %zu bytes", kFbDev, s->w, s->h, s->stride, s->size);
    return true;
}

// A geometry that is not usable yet (the overlay is configured when AA
// starts) is retried every tick.
bool src_open_fb(Source *s) {
    s->fd = open(kFbDev, O_RDONLY | O_CLOEXEC);
    if (s->fd < 0) { LOGE("open %s: %s", kFbDev, strerror(errno)); return false; }
    s->is_fb = true;
    src_map(s);
    return true;
}

bool src_open_raw(Source *s, const char *path, int w, int h) {
    FILE *f = fopen(path, "rb");
    if (!f) { LOGE("open %s: %s", path, strerror(errno)); return false; }
    s->w = w; s->h = h; s->stride = w * 2; s->size = static_cast<size_t>(s->stride) * h;
    s->base = static_cast<uint8_t *>(malloc(s->size));
    bool ok = s->base && fread(s->base, 1, s->size, f) == s->size;
    fclose(f);
    if (!ok) { LOGE("%s: short read (want %zu bytes of UYVY)", path, s->size); return false; }
    return true;
}

void src_close(Source *s) {
    if (s->is_fb) {
        if (s->base) munmap(s->base, s->size);
        if (s->fd >= 0) close(s->fd);
    } else {
        free(s->base);
    }
    s->base = nullptr;
    s->fd = -1;
}

// True while the overlay is shown. Raw-file mode and drivers without the
// ioctl count as shown.
bool src_visible(const Source *s) {
    if (!s->is_fb) return true;
    uint32_t blank = 0;
    if (ioctl(s->fd, MXCFB_GET_FB_BLANK, &blank) != 0) return true;
    return blank == FB_BLANK_UNBLANK;
}

// Once per tick: find the displayed page (it flips every decoded frame), and
// remap if the overlay was reconfigured. False while it cannot be read.
bool src_tick(Source *s) {
    if (!s->is_fb) return true;
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    if (ioctl(s->fd, FBIOGET_VSCREENINFO, &v) || ioctl(s->fd, FBIOGET_FSCREENINFO, &f)) return false;
    if (s->base && (static_cast<int>(v.xres) != s->w || static_cast<int>(v.yres) != s->h ||
                    v.bits_per_pixel != 16 || static_cast<int>(f.line_length) != s->stride ||
                    f.smem_len != s->size || f.smem_start != s->mem)) {
        LOGD("%s reconfigured, remapping", kFbDev);
        munmap(s->base, s->size);
        s->base = nullptr;
    }
    if (!s->base && !src_map(s)) return false;
    if (v.yoffset != s->yoff) { s->flips++; s->yoff = v.yoffset; }
    const size_t off = static_cast<size_t>(v.yoffset) * s->stride;
    s->page = off + static_cast<size_t>(s->h) * s->stride <= s->size ? off : 0;
    return true;
}

inline const uint8_t *src_row(const Source *s, int y) {
    return s->base + s->page + static_cast<size_t>(y) * s->stride;
}

// Luma of one pixel, read straight from the page (gate samples only).
inline int src_y(const Source *s, int x, int y) {
    return src_row(s, y)[x * 2 + 1];
}

// One pixel YUV -> RGB888, full-range BT.601 fixed point
// (1.402, 0.344, 0.714, 1.772 << 8).
inline void yuv_rgb(int y, int u, int v, uint8_t *d) {
    u -= 128;
    v -= 128;
    d[0] = static_cast<uint8_t>(clamp8(y + ((359 * v) >> 8)));
    d[1] = static_cast<uint8_t>(clamp8(y - ((88 * u) >> 8) - ((183 * v) >> 8)));
    d[2] = static_cast<uint8_t>(clamp8(y + ((454 * u) >> 8)));
}

// A row of UYVY pixel pairs -> RGB888.
void uyvy_rgb(const uint8_t *p, int npairs, uint8_t *d) {
    for (int i = 0; i < npairs; i++, p += 4, d += 6) {
        yuv_rgb(p[1], p[0], p[2], d);
        yuv_rgb(p[3], p[0], p[2], d + 3);
    }
}

// Copy a rect out of the page with one memcpy per row (fb memory is uncached;
// bursts beat per-byte loads), then convert UYVY to RGB888 if rgb is given.
// x0 and w are made even so chroma pairs stay intact and clipped to the
// screen; rows outside it give nothing (hash 0). Returns the adjusted x0/w via
// pointers and an FNV-1a hash of the raw bytes for the unchanged-window skip.
uint32_t src_rect(const Source *s, int *x0, int y0, int *w, int h, uint8_t *raw, uint8_t *rgb) {
    int xa = *x0 & ~1;
    int wa = (*w + (*x0 - xa) + 1) & ~1;
    if (xa < 0) xa = 0;
    if (xa + wa > s->w) wa = (s->w - xa) & ~1;
    *x0 = xa; *w = wa;
    if (y0 < 0 || h < 0 || y0 + h > s->h || wa <= 0) return 0;
    uint32_t hash = 2166136261u;
    for (int y = 0; y < h; y++) {
        uint8_t *dst = raw + static_cast<size_t>(y) * wa * 2;
        memcpy(dst, src_row(s, y0 + y) + xa * 2, static_cast<size_t>(wa) * 2);
        for (int i = 0; i < wa * 2; i++) { hash ^= dst[i]; hash *= 16777619u; }
    }
    if (rgb)
        for (int y = 0; y < h; y++)
            uyvy_rgb(raw + static_cast<size_t>(y) * wa * 2, wa / 2, rgb + static_cast<size_t>(y) * wa * 3);
    return hash;
}

// ---- flavours and signs -----------------------------------------------------
//
// A flavour is one navigation app's rendering (google_maps, waze, ...): a directory
// <data>/<flavour>/ with flavor.conf and the app's digit templates. Its
// flavor.conf has one [section] per sign design the app draws (e.g. [eu] the
// round red-ring sign, [us] the black-framed rectangle); every section becomes
// a Sign, tried in file order. Templates: <flavour>/<section>/ if that holds
// any, else the flavour's own <flavour>/ (same font for all its signs).
//
// Android Auto screen designs: where the app draws its sign can differ between
// them. A [section] holds the sign on the coolwalk design; [section:<design>]
// (after it) holds only what differs on that design, everything else and the
// templates are its [section]'s. On each design the reader looks only for the
// signs of that design: its own sections, and the plain ones that have none
// for it.

enum Style { STYLE_EU_RING = 1, STYLE_US_RECT = 2 };

// coolwalk: the app bar on a dark strip along a screen edge (the 2023 design,
// and the bottom bar before it). cielo: the 2026 redesign, the map to the
// screen edges and the app bar floating over it.
enum Design { DESIGN_COOLWALK = 0, DESIGN_CIELO = 1, DESIGN_N };
const char *const kDesignName[DESIGN_N] = {"coolwalk", "cielo"};

struct Tpl { int digit; float vec[kDW * kDH]; };

struct Sign {
    char  name[48]   = {0};        // "<flavour>/<section>[:<design>]"
    int   design     = DESIGN_COOLWALK;   // the AA design this sign is for
    unsigned designs = 0;          // a plain section: designs with their own section
    bool  owns_tpl   = false;      // a design section shares its section's templates
    int   style      = STYLE_EU_RING;
    int   box_w      = 34, box_h = 37;   // outer ring / frame bbox, px
    int   digit_h    = 16;
    int   digit_pitch = 11;
    int   anchors[kMaxAnchors][2];
    int   nanchors   = 0;
    int   band[4]    = {300, 330, 800, 470};
    int   value_step = 5, value_min = 5, value_max = 180;
    float ncc_min    = 0.70f;
    float ncc_margin = 0.06f;
    int   red_hue_lo = 14, red_hue_hi = 241, red_sat_min = 90, red_val_min = 70;
    int   black_val_max = 80, black_sat_max = 110;
    int   white_sat_max = 70, white_val_min = 140;
    Tpl  *tpl        = nullptr;
    int   ntpl       = 0;
    int   tpl_digits = 0;          // bitmask of digits that have a template
    int   seed_digits = 0;         // ... of those, only a seed
    // The geometry as written (at kRefDensity, kRefPar); box_w .. band above
    // are it scaled to the AA density in use (scale_sign).
    struct Geo {
        int box_w, box_h, digit_h, digit_pitch;
        int anchors[kMaxAnchors][2];
        int band[4];
    } conf;
    int   win_mx     = kWinMargin, win_my = kWinMargin;   // window margin at that density
    bool  usable     = true;       // false: out of range at the density in use

    // runtime
    bool     have_last = false;
    bool     last_read = false;    // the tracked sign was read, not just seen
    int      last_cx = 0, last_cy = 0;
    uint32_t last_hash = 0;
    int      search_wait = 0;
    int      search_miss = 0;      // empty searches in a row
};

void trim(char *s) {
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
}

bool read_pgm(const char *path, uint8_t *out, int want_w, int want_h) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    int w = 0, h = 0, maxv = 0;
    bool ok = fscanf(f, "P5 %d %d %d", &w, &h, &maxv) == 3 && w == want_w && h == want_h &&
              maxv == 255 && fgetc(f) != EOF &&
              fread(out, 1, static_cast<size_t>(w) * h, f) == static_cast<size_t>(w) * h;
    fclose(f);
    return ok;
}

void normalize(const uint8_t *g, float *vec) {
    const int n = kDW * kDH;
    float mean = 0;
    for (int i = 0; i < n; i++) mean += g[i];
    mean /= n;
    float nrm = 0;
    for (int i = 0; i < n; i++) { vec[i] = g[i] - mean; nrm += vec[i] * vec[i]; }
    nrm = sqrtf(nrm);
    if (nrm > 1e-3f) for (int i = 0; i < n; i++) vec[i] /= nrm;
}

// Every <dir>/<digit>.pgm and <dir>/<digit>_<anything>.pgm (the first
// character is the digit), skipping digits in the skip mask. Returns the
// mask of digits loaded.
int load_template_dir(Sign *s, const char *dir, int skip) {
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    int got = 0;
    struct dirent *e;
    while ((e = readdir(dp)) != nullptr && s->ntpl < kMaxTpl) {
        const char *nm = e->d_name;
        size_t len = strlen(nm);
        if (nm[0] < '0' || nm[0] > '9' || (nm[1] != '.' && nm[1] != '_') || len < 5 ||
            strcmp(nm + len - 4, ".pgm") != 0)
            continue;
        int d = nm[0] - '0';
        if (skip & (1 << d)) continue;
        char fp[600];
        snprintf(fp, sizeof fp, "%s/%s", dir, nm);
        uint8_t g[kDW * kDH];
        if (!read_pgm(fp, g, kDW, kDH)) continue;
        s->tpl[s->ntpl].digit = d;
        normalize(g, s->tpl[s->ntpl].vec);
        s->ntpl++;
        got |= 1 << d;
    }
    closedir(dp);
    return got;
}

// Templates captured from the car's screen in <dir>; <dir>/seed/ (rendered
// stand-ins) only for digits with none of those.
void load_templates(Sign *s, const char *dir) {
    s->tpl_digits = load_template_dir(s, dir, 0);
    char seed[600];
    snprintf(seed, sizeof seed, "%s/seed", dir);
    s->seed_digits = load_template_dir(s, seed, s->tpl_digits);
    s->tpl_digits |= s->seed_digits;
}

// A number from lo to hi with nothing after it ("0,7" is not 0.7).
bool read_float(const char *val, float lo, float hi, float *out) {
    char *end = nullptr;
    const double v = strtod(val, &end);
    if (end == val) return false;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end || v < lo || v > hi) return false;
    *out = static_cast<float>(v);
    return true;
}

// A flavor.conf value that does not parse: the flavour is not used.
void bad_value(const Sign *s, const char *key, const char *val, bool *bad) {
    LOGE("sign %s: cannot read %s = '%s'", s->name, key, val);
    *bad = true;
}

bool finish_sign(Sign *s, const char *data, const char *flavour, const char *section) {
    if (s->value_step < 1) s->value_step = 1;
    if (s->value_min < 5) {                        // the shim drops anything below 5
        LOGW("sign %s: values from %d raised to 5", s->name, s->value_min);
        s->value_min = 5;
    }
    if (s->value_max > 250) s->value_max = 250;    // 0xFF is reserved on the wire
    // + 2: the window is widened to whole UYVY pixel pairs.
    if (s->box_w + kWinMargin + 2 > kMaxWin || s->box_h + kWinMargin + 2 > kMaxWin ||
        s->box_w < 8 || s->box_h < 8) {
        LOGE("sign %s: size %dx%d out of range", s->name, s->box_w, s->box_h);
        return false;
    }
    if (s->digit_h < 4 || s->digit_pitch < 2 || s->value_min > s->value_max) {
        LOGE("sign %s: digit_h %d, digit_pitch %d or values %d..%d out of range", s->name,
             s->digit_h, s->digit_pitch, s->value_min, s->value_max);
        return false;
    }
    // The band is measured on the 800x480 reference screen.
    if (s->band[0] < 0 || s->band[1] < 0 || s->band[2] > kRefW || s->band[3] > kRefH ||
        s->band[0] >= s->band[2] || s->band[1] >= s->band[3]) {
        LOGE("sign %s: band %d,%d,%d,%d out of range", s->name, s->band[0], s->band[1], s->band[2],
             s->band[3]);
        return false;
    }
    s->conf.box_w = s->box_w;
    s->conf.box_h = s->box_h;
    s->conf.digit_h = s->digit_h;
    s->conf.digit_pitch = s->digit_pitch;
    memcpy(s->conf.anchors, s->anchors, sizeof s->conf.anchors);
    memcpy(s->conf.band, s->band, sizeof s->conf.band);
    if (s->design == DESIGN_COOLWALK) {   // a design section has its section's
        s->tpl = static_cast<Tpl *>(calloc(kMaxTpl, sizeof(Tpl)));
        if (!s->tpl) return false;
        s->owns_tpl = true;
        char dir[512];
        snprintf(dir, sizeof dir, "%s/%s/%s", data, flavour, section);
        load_templates(s, dir);
        if (!s->ntpl) {
            snprintf(dir, sizeof dir, "%s/%s", data, flavour);
            load_templates(s, dir);
        }
    }
    char have[16] = {0}, seeds[16] = {0};
    int k = 0, ks = 0;
    for (int d = 0; d <= 9; d++) {
        if (s->tpl_digits & ~s->seed_digits & (1 << d)) have[k++] = static_cast<char>('0' + d);
        if (s->seed_digits & (1 << d)) seeds[ks++] = static_cast<char>('0' + d);
    }
    LOGD("sign %s: %s %dx%d, %d anchors, values %d..%d step %d, %d templates (digits '%s', seeds '%s')",
         s->name, s->style == STYLE_US_RECT ? "us_rect" : "eu_ring", s->box_w, s->box_h,
         s->nanchors, s->value_min, s->value_max, s->value_step, s->ntpl, have, seeds);
    return true;
}

// Load every [section] of <data>/<flavour>/flavor.conf into out[]. Returns
// the number of signs added, -1 if the flavour is absent, -2 on a bad file
// (nothing added).
int load_flavour(const char *data, const char *flavour, Sign *out, int room) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s/flavor.conf", data, flavour);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int n = 0;
    Sign *s = nullptr;
    char section[32] = {0};
    char line[512];
    bool bad = false;
    while (!bad && fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        trim(p);
        if (*p == '[') {
            if (s && !finish_sign(s, data, flavour, section)) { bad = true; break; }
            s = nullptr;
            if (n == room) { LOGW("flavour %s: too many signs", flavour); break; }
            char *end = strchr(p, ']');
            if (!end) { bad = true; break; }
            *end = 0;
            snprintf(section, sizeof section, "%s", p + 1);
            char *colon = strchr(section, ':');
            if (colon) {
                // [section:<design>]: its [section] with this design's changes.
                *colon = 0;
                int d = 0;
                while (d < DESIGN_N && strcmp(colon + 1, kDesignName[d]) != 0) d++;
                char base[64];
                snprintf(base, sizeof base, "%s/%s", flavour, section);
                Sign *b = nullptr;
                for (int i = 0; i < n && !b; i++)
                    if (out[i].design == DESIGN_COOLWALK && !strcmp(out[i].name, base)) b = &out[i];
                if (d == DESIGN_COOLWALK || d == DESIGN_N || !b || (b->designs & (1u << d))) {
                    LOGE("flavour %s: [%s:%s]: %s", flavour, section, colon + 1,
                         d == DESIGN_COOLWALK || d == DESIGN_N ? "no such AA screen design"
                         : !b ? "no [section] before it" : "given twice");
                    bad = true;
                    break;
                }
                s = &out[n++];
                *s = *b;
                s->design = d;
                s->designs = 0;
                s->owns_tpl = false;
                b->designs |= 1u << d;
                const size_t nl = strlen(s->name);   // "<flavour>/<section>", from *b
                snprintf(s->name + nl, sizeof s->name - nl, ":%s", kDesignName[d]);
                continue;
            }
            s = &out[n++];
            snprintf(s->name, sizeof s->name, "%s/%s", flavour, section);
            continue;
        }
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = p, *val = eq + 1;
        trim(key);
        while (*val == ' ' || *val == '\t') val++;
        if (!s) {
            if (strcmp(key, "priority") != 0)   // read by flavour_priority()
                LOGW("flavour %s: key '%s' outside a [sign] section", flavour, key);
            continue;
        }
        if (!strcmp(key, "style")) {
            if (!strcmp(val, "eu_ring")) s->style = STYLE_EU_RING;
            else if (!strcmp(val, "us_rect")) s->style = STYLE_US_RECT;
            else { LOGE("sign %s: unknown style '%s'", s->name, val); bad = true; }
        } else if (!strcmp(key, "size")) {
            if (sscanf(val, "%dx%d", &s->box_w, &s->box_h) != 2) bad_value(s, key, val, &bad);
        } else if (!strcmp(key, "digit_h")) {
            s->digit_h = atoi(val);
        } else if (!strcmp(key, "digit_pitch")) {
            s->digit_pitch = atoi(val);
        } else if (!strcmp(key, "anchors")) {
            s->nanchors = 0;
            char *q = val;
            int x, y, k;
            while (s->nanchors < kMaxAnchors && sscanf(q, " %d,%d%n", &x, &y, &k) == 2) {
                s->anchors[s->nanchors][0] = x;
                s->anchors[s->nanchors][1] = y;
                s->nanchors++;
                q += k;
            }
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (*q) bad_value(s, key, val, &bad);   // a pair that does not parse, or too many
        } else if (!strcmp(key, "band")) {
            if (sscanf(val, "%d,%d,%d,%d", &s->band[0], &s->band[1], &s->band[2], &s->band[3]) != 4)
                bad_value(s, key, val, &bad);
        } else if (!strcmp(key, "values")) {
            if (sscanf(val, "%d %d %d", &s->value_step, &s->value_min, &s->value_max) != 3)
                bad_value(s, key, val, &bad);
        } else if (!strcmp(key, "ncc_min")) {
            if (!read_float(val, 0.5f, 1.0f, &s->ncc_min)) bad_value(s, key, val, &bad);
        } else if (!strcmp(key, "ncc_margin")) {
            if (!read_float(val, 0.0f, 0.5f, &s->ncc_margin)) bad_value(s, key, val, &bad);
        } else if (!strcmp(key, "red")) {
            if (sscanf(val, "%d %d %d %d", &s->red_hue_lo, &s->red_hue_hi, &s->red_sat_min, &s->red_val_min) != 4)
                bad_value(s, key, val, &bad);
        } else if (!strcmp(key, "black")) {
            if (sscanf(val, "%d %d", &s->black_val_max, &s->black_sat_max) != 2) bad_value(s, key, val, &bad);
        } else if (!strcmp(key, "white")) {
            if (sscanf(val, "%d %d", &s->white_sat_max, &s->white_val_min) != 2) bad_value(s, key, val, &bad);
        } else {
            LOGW("sign %s: ignoring unknown key '%s'", s->name, key);
        }
    }
    fclose(f);
    if (!bad && s && !finish_sign(s, data, flavour, section)) bad = true;
    if (bad) {
        for (int i = 0; i < n; i++) {
            if (out[i].owns_tpl) free(out[i].tpl);
            out[i] = Sign();
        }
        return -2;
    }
    return n;
}

// ---- detection ------------------------------------------------------------

enum Status { ST_NONE = 0, ST_RING = 1, ST_READ = 2 };   // RING: sign seen, value not read

struct Result {
    int     status  = ST_NONE;
    int     value   = -1;
    float   conf    = 0;
    int     cx = 0, cy = 0;
    char    digits[kMaxDigits + 1] = {0};   // '?' where unreadable
    int     ndig    = 0;
    uint8_t patch[kMaxDigits][kDW * kDH];
    // The digits as the first cut gives them (= patch unless a moved cut
    // read): what an unreadable tick is compared with to tell the same sign.
    uint8_t first_patch[kMaxDigits][kDW * kDH];
    int     first_ndig = 0;
    // the sign window, for --harvest and the kept files
    int     wx = 0, wy = 0, ww = 0, wh = 0;
    uint8_t rgb[kMaxWin * kMaxWin * 3];
};

struct Win {
    uint8_t raw[kMaxWin * kMaxWin * 2];
    uint8_t rgb[kMaxWin * kMaxWin * 3];
    uint8_t S[kMaxWin * kMaxWin], V[kMaxWin * kMaxWin], L[kMaxWin * kMaxWin];
    uint8_t mark[kMaxWin * kMaxWin];   // outline colour (red ring / black frame)
    uint8_t zone[kMaxWin * kMaxWin];   // where digits are looked for
    int     stack[kMaxWin * kMaxWin];  // flood fill
};

Win g_win;

// The outline colour of a sign: red for the ring, near-black for the frame.
inline bool is_mark(const Sign *s, int h, int sat, int v) {
    if (s->style == STYLE_US_RECT) return v <= s->black_val_max && sat <= s->black_sat_max;
    return (h <= s->red_hue_lo || h >= s->red_hue_hi) && sat >= s->red_sat_min && v >= s->red_val_min;
}

// Normalised elliptical radius squared, scaled by 1024 (1024 == on the ellipse).
inline int rho2(int dx2, int dy2, int rx, int ry) {
    // (dx/rx)^2 + (dy/ry)^2, computed as integers: dx2 and dy2 are 2x offsets.
    const int64_t num = static_cast<int64_t>(dx2) * dx2 * ry * ry + static_cast<int64_t>(dy2) * dy2 * rx * rx;
    const int64_t den = static_cast<int64_t>(4) * rx * rx * ry * ry;
    return static_cast<int>(num * 1024 / den);
}

// Normalised rectangular (Chebyshev) radius, scaled by 1024 (1024 == on the box).
inline int cheb(int dx2, int dy2, int rx, int ry) {
    int ax = dx2 < 0 ? -dx2 : dx2, ay = dy2 < 0 ? -dy2 : dy2;
    int a = ax * 512 / rx, b = ay * 512 / ry;
    return a > b ? a : b;
}

float ncc(const float *a, const float *b) {
    float s = 0;
    for (int i = 0; i < kDW * kDH; i++) s += a[i] * b[i];
    return s;
}

// Whether two sets of digit patches show the same digits.
bool same_digits(const uint8_t (*a)[kDW * kDH], int na, const uint8_t (*b)[kDW * kDH], int nb) {
    if (na != nb) return false;
    for (int k = 0; k < na; k++) {
        float va[kDW * kDH], vb[kDW * kDH];
        normalize(a[k], va);
        normalize(b[k], vb);
        if (ncc(va, vb) < 0.85f) return false;
    }
    return true;
}

// Classify one normalised digit patch. Returns digit or -1, *score = best NCC.
int classify(const Sign *s, const uint8_t *patch, float *score) {
    float vec[kDW * kDH];
    normalize(patch, vec);
    float best[10];
    for (int d = 0; d < 10; d++) best[d] = -2;
    for (int t = 0; t < s->ntpl; t++) {
        float sc = ncc(vec, s->tpl[t].vec);
        if (sc > best[s->tpl[t].digit]) best[s->tpl[t].digit] = sc;
    }
    int bd = -1;
    float b1 = -2, b2 = -2;
    for (int d = 0; d < 10; d++) {
        if (best[d] > b1) { b2 = b1; b1 = best[d]; bd = d; }
        else if (best[d] > b2) b2 = best[d];
    }
    *score = b1 < -1 ? 0 : b1;
    if (bd < 0 || b1 < s->ncc_min || b1 - b2 < s->ncc_margin) return -1;
    return bd;
}

// Red ring: fit the annulus, require all 8 sectors and a white interior.
// On success fills the digit zone (interior, ring excluded) and the centre.
// Red joined to the window edge is not the ring, which sits inside its window
// (e.g. a red map feature showing just past the sign). Marks it 2, so the ring
// fit can leave it out; returns how many pixels that is.
int mark_edge_red(int ww, int wh) {
    Win &W = g_win;
    int n = 0, sp = 0;
    auto push = [&](int i) {
        if (W.mark[i] != 1) return;
        W.mark[i] = 2;
        W.stack[sp++] = i;
        n++;
    };
    for (int x = 0; x < ww; x++) { push(x); push((wh - 1) * ww + x); }
    for (int y = 0; y < wh; y++) { push(y * ww); push(y * ww + ww - 1); }
    while (sp > 0) {
        const int i = W.stack[--sp], x = i % ww, y = i / ww;
        if (x > 0) push(i - 1);
        if (x < ww - 1) push(i + 1);
        if (y > 0) push(i - ww);
        if (y < wh - 1) push(i + ww);
    }
    return n;
}

// Ring pixels: marks up to max_mark (1 = without the red at the window edge).
bool fit_ring(const Sign *s, int ww, int wh, int *ccx2, int *ccy2, uint8_t max_mark) {
    Win &W = g_win;
    const int rx = s->box_w / 2, ry = s->box_h / 2;
    // Red pixels in an annulus around the current centre estimate; re-centre
    // on their bbox, twice.
    int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0, nred = 0;
    for (int pass = 0; pass < 2; pass++) {
        bx0 = ww; by0 = wh; bx1 = -1; by1 = -1; nred = 0;
        for (int y = 0; y < wh; y++)
            for (int x = 0; x < ww; x++) {
                const uint8_t m = W.mark[y * ww + x];
                if (m == 0 || m > max_mark) continue;
                int r = rho2(2 * x + 1 - *ccx2, 2 * y + 1 - *ccy2, rx, ry);
                if (r < 500 || r > 1750) continue;          // rho ~0.70 .. 1.30
                nred++;
                if (x < bx0) bx0 = x;
                if (x > bx1) bx1 = x;
                if (y < by0) by0 = y;
                if (y > by1) by1 = y;
            }
        if (nred == 0) return false;
        *ccx2 = bx0 + bx1 + 1;
        *ccy2 = by0 + by1 + 1;
    }
    int rw = bx1 - bx0 + 1, rh = by1 - by0 + 1;
    if (nred < s->box_w * s->box_h / 10) return false;
    if (rw * 5 < s->box_w * 4 || rw * 5 > s->box_w * 6) return false;   // +-20 %
    if (rh * 5 < s->box_h * 4 || rh * 5 > s->box_h * 6) return false;
    const int frx = rw / 2 > 0 ? rw / 2 : 1, fry = rh / 2 > 0 ? rh / 2 : 1;

    // The ring must close: red in all 8 sectors around the fitted centre.
    int sector[8] = {0};
    for (int y = 0; y < wh; y++)
        for (int x = 0; x < ww; x++) {
            const uint8_t m = W.mark[y * ww + x];
            if (m == 0 || m > max_mark) continue;
            int dx2 = 2 * x + 1 - *ccx2, dy2 = 2 * y + 1 - *ccy2;
            int r = rho2(dx2, dy2, frx, fry);
            if (r < 600 || r > 1500) continue;
            int ax = dx2 < 0 ? -dx2 : dx2, ay = dy2 < 0 ? -dy2 : dy2;
            sector[(dx2 >= 0 ? 0 : 4) + (dy2 >= 0 ? 0 : 2) + (ax >= ay ? 0 : 1)]++;
        }
    for (int k = 0; k < 8; k++) if (sector[k] < 3) return false;

    // Interior: mostly white, almost nothing coloured (rejects e.g. STOP signs).
    int in_n = 0, in_white = 0, in_col = 0;
    for (int y = 0; y < wh; y++)
        for (int x = 0; x < ww; x++) {
            int i = y * ww + x;
            int r = rho2(2 * x + 1 - *ccx2, 2 * y + 1 - *ccy2, frx, fry);
            W.zone[i] = r < 620 && !W.mark[i];               // rho < ~0.78, ring excluded
            if (r >= 560) continue;                          // rho < ~0.74
            in_n++;
            if (W.S[i] <= s->white_sat_max && W.V[i] >= s->white_val_min) in_white++;
            else if (W.S[i] > s->red_sat_min && W.V[i] >= s->red_val_min) in_col++;
        }
    return in_n > 0 && in_white * 100 >= in_n * 40 && in_col * 100 <= in_n * 10;
}

// Black-framed rectangle: fit the frame from dark pixels in the outer band,
// require all four sides (corners are rounded, so only their middle 60 %)
// and a white interior. Digit zone = the topmost band of inked rows inside
// the frame that is as tall as a digit (the unit line below it is smaller).
bool fit_rect(const Sign *s, int ww, int wh, int *ccx2, int *ccy2) {
    Win &W = g_win;
    const int rx = s->box_w / 2, ry = s->box_h / 2;
    int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0, nmark = 0;
    for (int pass = 0; pass < 2; pass++) {
        bx0 = ww; by0 = wh; bx1 = -1; by1 = -1; nmark = 0;
        for (int y = 0; y < wh; y++)
            for (int x = 0; x < ww; x++) {
                if (!W.mark[y * ww + x]) continue;
                int c = cheb(2 * x + 1 - *ccx2, 2 * y + 1 - *ccy2, rx, ry);
                if (c < 820 || c > 1230) continue;          // outer band 0.80 .. 1.20
                nmark++;
                if (x < bx0) bx0 = x;
                if (x > bx1) bx1 = x;
                if (y < by0) by0 = y;
                if (y > by1) by1 = y;
            }
        if (nmark == 0) return false;
        *ccx2 = bx0 + bx1 + 1;
        *ccy2 = by0 + by1 + 1;
    }
    int fw = bx1 - bx0 + 1, fh = by1 - by0 + 1;
    if (fw * 5 < s->box_w * 4 || fw * 5 > s->box_w * 6) return false;
    if (fh * 5 < s->box_h * 4 || fh * 5 > s->box_h * 6) return false;

    // Each side: a dark pixel within 3 px of the edge in >= 60 % of the
    // positions along its middle 60 %.
    int side_ok = 0;
    for (int side = 0; side < 4; side++) {
        bool vertical = side < 2;                       // 0 left, 1 right, 2 top, 3 bottom
        int len = vertical ? fh : fw;
        int from = (vertical ? by0 : bx0) + len / 5, to = (vertical ? by0 : bx0) + len * 4 / 5;
        int edge = side == 0 ? bx0 : side == 1 ? bx1 : side == 2 ? by0 : by1;
        int hits = 0, tot = 0;
        for (int t = from; t < to; t++) {
            tot++;
            for (int d = -1; d <= 3; d++) {
                int e = (side == 1 || side == 3) ? edge - d : edge + d;
                int x = vertical ? e : t, y = vertical ? t : e;
                if (x >= 0 && y >= 0 && x < ww && y < wh && W.mark[y * ww + x]) { hits++; break; }
            }
        }
        if (tot && hits * 10 >= tot * 6) side_ok++;
    }
    if (side_ok < 4) return false;

    const int frx = fw / 2 > 0 ? fw / 2 : 1, fry = fh / 2 > 0 ? fh / 2 : 1;
    int in_n = 0, in_white = 0, in_col = 0;
    bool row_ink[kMaxWin] = {false};
    for (int y = 0; y < wh; y++)
        for (int x = 0; x < ww; x++) {
            int i = y * ww + x;
            int c = cheb(2 * x + 1 - *ccx2, 2 * y + 1 - *ccy2, frx, fry);
            W.zone[i] = c < 800;                              // inside the frame
            if (W.zone[i] && W.mark[i]) row_ink[y] = true;
            if (c >= 760) continue;
            in_n++;
            if (W.S[i] <= s->white_sat_max && W.V[i] >= s->white_val_min) in_white++;
            else if (W.S[i] > s->red_sat_min && W.V[i] >= s->red_val_min) in_col++;
        }
    if (in_n == 0 || in_white * 100 < in_n * 40 || in_col * 100 > in_n * 10) return false;

    int ztop = -1, zbot = -1;
    for (int y = 0; y < wh && ztop < 0;) {
        if (!row_ink[y]) { y++; continue; }
        int y0 = y;
        while (y < wh && row_ink[y]) y++;
        int hgt = y - y0;
        if (hgt * 10 >= s->digit_h * 6 && hgt * 10 <= s->digit_h * 14) { ztop = y0; zbot = y - 1; }
    }
    for (int y = 0; y < wh; y++)
        if (y < ztop - 1 || y > zbot + 1 || ztop < 0)
            for (int x = 0; x < ww; x++) W.zone[y * ww + x] = 0;
    return true;
}

// A digit's columns x0..x1 and rows y0..y1 in the sign window.
struct DigitSpan { int x0, x1, y0, y1; };

// What read_digits leaves in a Result, saved while it tries another cut.
struct DigitRead {
    int     status, value;
    float   conf;
    char    digits[kMaxDigits + 1];
    int     ndig;
    uint8_t patch[kMaxDigits][kDW * kDH];
};

void save_read(const Result *r, DigitRead *d) {
    d->status = r->status;
    d->value  = r->value;
    d->conf   = r->conf;
    d->ndig   = r->ndig;
    memcpy(d->digits, r->digits, sizeof d->digits);
    memcpy(d->patch, r->patch, sizeof d->patch);
}

void load_read(const DigitRead *d, Result *r) {
    r->status = d->status;
    r->value  = d->value;
    r->conf   = d->conf;
    r->ndig   = d->ndig;
    memcpy(r->digits, d->digits, sizeof r->digits);
    memcpy(r->patch, d->patch, sizeof r->patch);
}

// Classify the nd digits cut out of the zone and apply the value rule.
int classify_digits(const Sign *s, int ww, int wh, const DigitSpan *dig, int nd, Result *res) {
    Win &W = g_win;
    // Which digit's glyph each column belongs to (-1: the gap between two).
    signed char owner[kMaxWin];
    for (int x = 0; x < ww; x++) owner[x] = -1;
    for (int k = 0; k < nd; k++)
        for (int x = dig[k].x0; x <= dig[k].x1; x++) owner[x] = static_cast<signed char>(k);

    // Sample each digit into a fixed-aspect kDW x kDH box centred on the span
    // (box width = digit pitch at this glyph height, so a narrow '1' keeps its
    // shape). Anything outside the zone (ring, frame, window edge) is paper,
    // and so are the columns of the other digits: the box is wider than a
    // narrow glyph such as '7', and the next digit can sit inside it.
    float minsc = 2;
    int value = 0;
    bool all = true;
    for (int k = 0; k < nd; k++) {
        float cxk = (dig[k].x0 + dig[k].x1 + 1) * 0.5f;
        float bh = static_cast<float>(dig[k].y1 - dig[k].y0 + 1);
        float bw = s->digit_pitch * bh / s->digit_h;
        float bx = cxk - bw * 0.5f;
        float by = static_cast<float>(dig[k].y0);
        // The box moved by (ox, oy) pixels.
        auto sample = [&](float ox, float oy, uint8_t *patch) {
            for (int j = 0; j < kDH; j++) {
                float sy = by + oy + (j + 0.5f) * bh / kDH - 0.5f;
                int y0 = static_cast<int>(floorf(sy));
                float fy = sy - y0;
                for (int i = 0; i < kDW; i++) {
                    float sx = bx + ox + (i + 0.5f) * bw / kDW - 0.5f;
                    int x0 = static_cast<int>(floorf(sx));
                    float fx = sx - x0;
                    float acc = 0;
                    for (int q = 0; q < 4; q++) {
                        int xx = x0 + (q & 1), yy = y0 + (q >> 1);
                        float wgt = ((q & 1) ? fx : 1 - fx) * ((q >> 1) ? fy : 1 - fy);
                        int v = 255;
                        if (xx >= 0 && yy >= 0 && xx < ww && yy < wh && W.zone[yy * ww + xx] &&
                            (owner[xx] < 0 || owner[xx] == k))
                            v = W.L[yy * ww + xx];
                        acc += wgt * v;
                    }
                    patch[j * kDW + i] = static_cast<uint8_t>(acc + 0.5f);
                }
            }
        };
        uint8_t *patch = res->patch[k];
        sample(0, 0, patch);
        float sc = 0;
        int d = s->ntpl ? classify(s, patch, &sc) : -1;
        // The span is cut at whole pixels, so its box can sit half a pixel off
        // the glyph, which costs a narrow one much of its score: try a digit
        // that does not read in quarter-pixel steps around it. res->patch
        // stays as cut, for the hold comparison.
        if (s->ntpl && d < 0) {
            uint8_t moved[kDW * kDH];
            for (int a = -3; a <= 3; a++)
                for (int b = -1; b <= 1; b++) {
                    if (!a && !b) continue;
                    sample(a * 0.25f, b * 0.25f, moved);
                    float msc = 0;
                    const int md = classify(s, moved, &msc);
                    if (msc <= sc) continue;
                    sc = msc;
                    d = md;
                }
        }
        if (!s->ntpl) sc = 0;
        res->digits[k] = d < 0 ? '?' : static_cast<char>('0' + d);
        if (sc < minsc) minsc = sc;
        if (d < 0) all = false;
        else value = value * 10 + d;
    }
    res->ndig = nd;
    res->digits[nd] = 0;
    res->conf = minsc;
    if (!all) return ST_RING;
    // Posted limits are multiples of the step (5): a read like 37 is a misread.
    if ((nd > 1 && res->digits[0] == '0') || value < s->value_min || value > s->value_max ||
        value % s->value_step != 0)
        return ST_RING;
    res->status = ST_READ;
    res->value  = value;
    return ST_READ;
}

// Read the number inside the zone: Otsu on luma, dark column spans of digit
// height, touching glyphs split at the pitch, per-digit NCC, value rule.
int read_digits(const Sign *s, int ww, int wh, Result *res) {
    Win &W = g_win;
    int hist[256] = {0};
    int tot = 0;
    for (int i = 0; i < ww * wh; i++) {
        if (!W.zone[i]) continue;
        hist[W.L[i]]++;
        tot++;
    }
    if (tot == 0) return ST_RING;
    double sum = 0;
    for (int t = 0; t < 256; t++) sum += static_cast<double>(t) * hist[t];
    double sumb = 0, best = -1;
    int wb = 0, thr = 128;
    for (int t = 0; t < 256; t++) {
        wb += hist[t];
        if (wb == 0) continue;
        int wf = tot - wb;
        if (wf == 0) break;
        sumb += static_cast<double>(t) * hist[t];
        double mb = sumb / wb, mf = (sum - sumb) / wf;
        double between = static_cast<double>(wb) * wf * (mb - mf) * (mb - mf);
        if (between > best) { best = between; thr = t + 1; }
    }

    // Column profile of dark pixels.
    int colmin[kMaxWin], colmax[kMaxWin], colcnt[kMaxWin];
    for (int x = 0; x < ww; x++) { colmin[x] = wh; colmax[x] = -1; colcnt[x] = 0; }
    for (int y = 0; y < wh; y++)
        for (int x = 0; x < ww; x++) {
            int i = y * ww + x;
            if (!W.zone[i] || W.L[i] >= thr) continue;
            colcnt[x]++;
            if (y < colmin[x]) colmin[x] = y;
            if (y > colmax[x]) colmax[x] = y;
        }
    typedef DigitSpan Span;
    Span spans[8];
    int nsp = 0;
    for (int x = 0; x < ww && nsp < 8;) {
        if (!colcnt[x]) { x++; continue; }
        Span sp = {x, x, colmin[x], colmax[x]};
        while (x < ww && colcnt[x]) {
            sp.x1 = x;
            if (colmin[x] < sp.y0) sp.y0 = colmin[x];
            if (colmax[x] > sp.y1) sp.y1 = colmax[x];
            x++;
        }
        // A glyph is one unbroken run of inked rows. Ink across a blank row
        // above or below it is not part of the digit: the inner edge of the
        // ring, darkened but grey where the video's chroma is shared with the
        // white interior. Keep the run holding the most ink.
        int ink = 0, run0 = -1, best0 = sp.y0, best1 = sp.y1, run_ink = 0, best_ink = -1;
        for (int y = sp.y0; y <= sp.y1 + 1; y++) {
            int n = 0;
            if (y <= sp.y1)
                for (int xx = sp.x0; xx <= sp.x1; xx++) {
                    int i = y * ww + xx;
                    n += W.zone[i] && W.L[i] < thr;
                }
            ink += n;
            if (n > 0) {
                if (run0 < 0) { run0 = y; run_ink = 0; }
                run_ink += n;
            } else if (run0 >= 0) {
                if (run_ink > best_ink) { best_ink = run_ink; best0 = run0; best1 = y - 1; }
                run0 = -1;
            }
        }
        sp.y0 = best0;
        sp.y1 = best1;
        int hgt = sp.y1 - sp.y0 + 1;
        if (hgt * 10 >= s->digit_h * 6 && hgt * 10 <= s->digit_h * 14) {
            spans[nsp++] = sp;
        } else if (ink >= s->digit_h) {
            // Too much ink for a speck, but not digit-shaped: never read the
            // number without it (dropping it would turn 50 into 5).
            snprintf(res->digits, sizeof res->digits, "???");
            return ST_RING;
        }
    }
    // Split touching glyphs at the digit pitch, scaled by the glyph height
    // actually seen (a 3-digit value is drawn smaller to fit).
    int nparts[8], cuts[8][kMaxDigits + 2], ncut = 0;
    for (int k = 0; k < nsp; k++) {
        int wdt = spans[k].x1 - spans[k].x0 + 1;
        int hgt = spans[k].y1 - spans[k].y0 + 1;
        int pitch = (s->digit_pitch * hgt + s->digit_h / 2) / s->digit_h;
        if (pitch < 2) pitch = 2;
        int parts = 1;
        if (wdt * 100 > pitch * 135) parts = (wdt + pitch / 2) / pitch;
        if (parts < 1) parts = 1;
        if (parts > kMaxDigits + 1) parts = kMaxDigits + 1;   // more is rejected below anyway
        // Each cut goes at the column with the least ink within a quarter
        // pitch of the even split: where the two glyphs only just touch.
        int *cut = cuts[k];
        cut[0] = spans[k].x0;
        cut[parts] = spans[k].x1 + 1;
        for (int p = 1; p < parts; p++) {
            int even = spans[k].x0 + wdt * p / parts, reach = pitch / 4 > 0 ? pitch / 4 : 1;
            cut[p] = even;
            for (int x = even - reach; x <= even + reach; x++)
                if (x > cut[p - 1] && x < cut[parts] && colcnt[x] < colcnt[cut[p]]) cut[p] = x;
        }
        nparts[k] = parts;
        ncut += parts - 1;
    }
    // The digits, with every cut moved by shift[] columns (one per cut, in
    // order); 0 if a moved cut leaves a digit under 2 columns.
    int shift[kMaxDigits + 2] = {0};
    Span dig[kMaxDigits + 1];
    auto cut_digits = [&](bool moved) -> int {
        int nd = 0, c = 0;
        for (int k = 0; k < nsp; k++) {
            const int parts = nparts[k];
            int cut[kMaxDigits + 2];
            for (int p = 0; p <= parts; p++)
                cut[p] = cuts[k][p] + (p > 0 && p < parts && c + p - 1 < kMaxDigits + 2 ? shift[c + p - 1] : 0);
            c += parts - 1;
            for (int p = 0; moved && parts > 1 && p < parts; p++)
                if (cut[p + 1] - cut[p] < 2) return 0;
            for (int p = 0; p < parts; p++) {
                if (nd > kMaxDigits) break;
                Span d = spans[k];
                d.x0 = cut[p];
                d.x1 = cut[p + 1] - 1;
                // A cut glyph takes its own height, within the span's: a taller
                // neighbour would otherwise shift and squash it in its box.
                if (parts > 1) {
                    int ya = wh, yb = -1;
                    for (int x = d.x0; x <= d.x1; x++) {
                        if (!colcnt[x]) continue;
                        if (colmin[x] < ya) ya = colmin[x];
                        if (colmax[x] > yb) yb = colmax[x];
                    }
                    if (ya < d.y0) ya = d.y0;
                    if (yb > d.y1) yb = d.y1;
                    if (yb >= ya) { d.y0 = ya; d.y1 = yb; }
                }
                dig[nd++] = d;
            }
        }
        return nd;
    };
    const int nd = cut_digits(false);
    if (nd < 1 || nd > kMaxDigits) {
        snprintf(res->digits, sizeof res->digits, "%s", nd < 1 ? "" : "???");
        return ST_RING;
    }
    const int st = classify_digits(s, ww, wh, dig, nd, res);
    memcpy(res->first_patch, res->patch, sizeof res->first_patch);
    res->first_ndig = res->ndig;
    if (st == ST_READ || ncut == 0 || ncut > 2) return st;

    // The cut column is shared by two glyphs: whose it is depends on the pair
    // (the end of a 4's bar, the side of a 0), and at small glyph sizes one
    // column decides the read. When the first cut does not read, the cuts one
    // column either way are tried, and the best-fitting read is kept. A moved
    // cut only fills in the digits the first cut could not read: one it read
    // must stay (one column more must never turn a 60 into an 80).
    DigitRead first, alt;
    save_read(res, &first);
    bool have = false;
    int combos = 1;
    for (int c = 0; c < ncut; c++) combos *= 3;
    for (int m = 1; m < combos; m++) {
        for (int c = 0, r = m; c < ncut; c++, r /= 3) shift[c] = r % 3 == 0 ? 0 : r % 3 == 1 ? -1 : 1;
        if (cut_digits(true) != nd) continue;
        if (classify_digits(s, ww, wh, dig, nd, res) != ST_READ) continue;
        bool keeps = true;
        for (int k = 0; k < nd; k++)
            if (first.digits[k] != '?' && first.digits[k] != res->digits[k]) keeps = false;
        if (keeps && (!have || res->conf > alt.conf)) {
            save_read(res, &alt);
            have = true;
        }
    }
    load_read(have ? &alt : &first, res);
    return have ? ST_READ : st;
}

// The window looked at for a sign centred at (cx, cy); false if it is not
// entirely on screen.
bool sign_window(const Source *src, const Sign *s, int cx, int cy, int *wx, int *wy, int *ww, int *wh) {
    *ww = s->box_w + s->win_mx;
    *wh = s->box_h + s->win_my;
    *wx = cx - *ww / 2;
    *wy = cy - *wh / 2;
    return *wx >= 0 && *wy >= 0 && *wx + *ww <= src->w && *wy + *wh <= src->h;
}

// Check for the sign centred near (cx, cy) and read it. A sign found off that
// centre can be cut by the window: if it does not read, it is looked at once
// more at its own centre (second: this is that look).
int verify_at(const Source *src, Sign *s, int cx, int cy, Result *res, bool allow_skip,
              uint32_t *hash_out, bool second = false) {
    int wx, wy, ww, wh;
    if (!sign_window(src, s, cx, cy, &wx, &wy, &ww, &wh)) return ST_NONE;
    Win &W = g_win;
    const uint32_t hash = src_rect(src, &wx, wy, &ww, wh, W.raw, nullptr);
    if (hash_out) *hash_out = hash;
    if (allow_skip && s->have_last && hash == s->last_hash && res->status == ST_READ) {
        return -1;   // unchanged since the last good read: caller keeps its result
    }
    // To RGB from the copy, not from the uncached page.
    for (int y = 0; y < wh; y++)
        uyvy_rgb(W.raw + static_cast<size_t>(y) * ww * 2, ww / 2, W.rgb + static_cast<size_t>(y) * ww * 3);
    const int n = ww * wh;
    for (int i = 0; i < n; i++) {
        int h, sat, v;
        const uint8_t *p = W.rgb + i * 3;
        rgb2hsv(p[0], p[1], p[2], &h, &sat, &v);
        W.S[i] = static_cast<uint8_t>(sat); W.V[i] = static_cast<uint8_t>(v);
        W.L[i] = luma(p[0], p[1], p[2]);
        W.mark[i] = is_mark(s, h, sat, v);
    }

    int ccx2 = (cx - wx) * 2, ccy2 = (cy - wy) * 2;   // centre in half-pixels
    bool ok;
    if (s->style == STYLE_US_RECT) {
        ok = fit_rect(s, ww, wh, &ccx2, &ccy2);
    } else {
        // Without the red at the window edge first, then with it.
        const int ccx0 = ccx2, ccy0 = ccy2;
        const bool edge = mark_edge_red(ww, wh) > 0;
        ok = fit_ring(s, ww, wh, &ccx2, &ccy2, 1);
        if (!ok && edge) {
            ccx2 = ccx0;
            ccy2 = ccy0;
            ok = fit_ring(s, ww, wh, &ccx2, &ccy2, 2);
        }
    }
    if (!ok) return ST_NONE;

    // Sign confirmed.
    res->status = ST_RING;
    res->value  = -1;
    res->conf   = 0;
    res->cx = wx + ccx2 / 2;
    res->cy = wy + ccy2 / 2;
    res->wx = wx; res->wy = wy; res->ww = ww; res->wh = wh;
    memcpy(res->rgb, W.rgb, static_cast<size_t>(n) * 3);
    res->ndig = 0;
    res->digits[0] = 0;
    const int st = read_digits(s, ww, wh, res);
    if (st == ST_READ || second || (abs(res->cx - cx) <= 1 && abs(res->cy - cy) <= 1)) return st;
    static Result centred;
    if (verify_at(src, s, res->cx, res->cy, &centred, false, nullptr, true) != ST_READ) return st;
    *res = centred;
    return ST_READ;
}

// Coarse band search: outline-colour mask at half resolution, dilated;
// connected components of sign size become candidate centres.
struct Band {
    int      cap = 0;                 // pixels the per-pixel buffers hold
    uint8_t *mask = nullptr, *tmp = nullptr;
    int     *lab = nullptr, *par = nullptr, *bx0 = nullptr, *by0 = nullptr, *bx1 = nullptr, *by1 = nullptr;
};
Band g_band;

// The band at half resolution (every second pixel of every second row: one
// sample per UYVY macropixel) as hue, saturation, value. Converted once per
// tick, only where a search asks, and shared by every sign's search: all signs
// usually search the same band, and only their colour rules differ.
struct HsvGrid {
    int       x0 = 0, y0 = 0;         // origin on the screen, px (even)
    int       w = 0, h = 0;           // size in samples
    uint8_t  *hsv = nullptr;          // w * h * 3
    uint32_t *stamp = nullptr;        // per row: the tick its samples are from
    int      *c0 = nullptr, *c1 = nullptr;   // per row: samples [c0, c1) are current
    uint8_t  *raw = nullptr;          // one row of UYVY
};
HsvGrid g_hsv;
uint32_t g_tick = 1;                  // bumped every tick

void hsv_free(HsvGrid *G) {
    free(G->hsv); free(G->stamp); free(G->c0); free(G->c1); free(G->raw);
    *G = HsvGrid();
}

// Make the grid cover sw x sh samples from (x0, y0), both even: it grows to
// the union with what it covers (a new density can move a band), never shrinks.
bool hsv_cover(int x0, int y0, int sw, int sh) {
    HsvGrid &G = g_hsv;
    int nx0 = x0, ny0 = y0, nx1 = x0 + sw * 2, ny1 = y0 + sh * 2;
    if (G.hsv) {
        const int gx1 = G.x0 + G.w * 2, gy1 = G.y0 + G.h * 2;
        if (nx0 >= G.x0 && ny0 >= G.y0 && nx1 <= gx1 && ny1 <= gy1) return true;
        if (G.x0 < nx0) nx0 = G.x0;
        if (G.y0 < ny0) ny0 = G.y0;
        if (gx1 > nx1) nx1 = gx1;
        if (gy1 > ny1) ny1 = gy1;
    }
    hsv_free(&G);
    const int w = (nx1 - nx0) / 2, h = (ny1 - ny0) / 2;
    G.hsv = static_cast<uint8_t *>(malloc(static_cast<size_t>(w) * h * 3));
    G.stamp = static_cast<uint32_t *>(calloc(h, sizeof(uint32_t)));
    G.c0 = static_cast<int *>(malloc(sizeof(int) * h));
    G.c1 = static_cast<int *>(malloc(sizeof(int) * h));
    G.raw = static_cast<uint8_t *>(malloc(static_cast<size_t>(w) * 4));
    if (!G.hsv || !G.stamp || !G.c0 || !G.c1 || !G.raw) {
        hsv_free(&G);
        return false;
    }
    G.x0 = nx0; G.y0 = ny0; G.w = w; G.h = h;
    return true;
}

void hsv_convert(const Source *src, int r, int a, int b) {
    HsvGrid &G = g_hsv;
    const size_t n = static_cast<size_t>(b - a) * 4;
    memcpy(G.raw, src_row(src, G.y0 + r * 2) + (G.x0 + a * 2) * 2, n);   // one read of the fb
    uint8_t *o = G.hsv + (static_cast<size_t>(r) * G.w + a) * 3;
    for (const uint8_t *p = G.raw; p < G.raw + n; p += 4, o += 3) {
        uint8_t c[3];
        yuv_rgb(p[1], p[0], p[2], c);
        int h, sat, v;
        rgb2hsv(c[0], c[1], c[2], &h, &sat, &v);
        o[0] = static_cast<uint8_t>(h);
        o[1] = static_cast<uint8_t>(sat);
        o[2] = static_cast<uint8_t>(v);
    }
}

// Row r of the grid with samples [a, b) current for this tick.
const uint8_t *hsv_row(const Source *src, int r, int a, int b) {
    HsvGrid &G = g_hsv;
    if (G.stamp[r] != g_tick) { G.stamp[r] = g_tick; G.c0[r] = G.c1[r] = a; }
    if (a < G.c0[r]) { hsv_convert(src, r, a, G.c0[r]); G.c0[r] = a; }
    if (b > G.c1[r]) { hsv_convert(src, r, G.c1[r], b); G.c1[r] = b; }
    return G.hsv + static_cast<size_t>(r) * G.w * 3;
}

int uf_find(int *p, int x) {
    int r = x;
    while (p[r] != r) r = p[r];
    while (p[x] != r) { int nx = p[x]; p[x] = r; x = nx; }
    return r;
}

int band_search(const Source *src, const Sign *fl, int cand[][2]) {
    int x0 = fl->band[0], y0 = fl->band[1], x1 = fl->band[2], y1 = fl->band[3];
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > src->w) x1 = src->w;
    if (y1 > src->h) y1 = src->h;
    int w = (x1 - (x0 & ~1)) & ~1;
    x0 &= ~1;
    y0 &= ~1;                         // the grid samples even rows
    if (w <= 4 || y1 - y0 <= 4) return 0;
    const int sw = w / 2, sh = (y1 - y0) / 2, n = sw * sh;
    if (!hsv_cover(x0, y0, sw, sh)) return 0;
    const int gx = (x0 - g_hsv.x0) / 2, gy = (y0 - g_hsv.y0) / 2;
    Band &B = g_band;
    if (n > B.cap) {
        free(B.mask); free(B.tmp);
        free(B.lab); free(B.par); free(B.bx0); free(B.by0); free(B.bx1); free(B.by1);
        B.mask = static_cast<uint8_t *>(malloc(n));
        B.tmp = static_cast<uint8_t *>(malloc(n));
        B.lab = static_cast<int *>(malloc(sizeof(int) * n));
        B.par = static_cast<int *>(malloc(sizeof(int) * (n + 1)));
        B.bx0 = static_cast<int *>(malloc(sizeof(int) * (n + 1)));
        B.by0 = static_cast<int *>(malloc(sizeof(int) * (n + 1)));
        B.bx1 = static_cast<int *>(malloc(sizeof(int) * (n + 1)));
        B.by1 = static_cast<int *>(malloc(sizeof(int) * (n + 1)));
        if (!B.mask || !B.tmp || !B.lab || !B.par || !B.bx0 || !B.by0 || !B.bx1 || !B.by1) {
            B.cap = 0;
            return 0;
        }
        B.cap = n;
    }
    for (int sy = 0; sy < sh; sy++) {
        const uint8_t *p = hsv_row(src, gy + sy, gx, gx + sw) + gx * 3;
        for (int sx = 0; sx < sw; sx++, p += 3) B.tmp[sy * sw + sx] = is_mark(fl, p[0], p[1], p[2]);
    }
    // Cross dilation joins the ring arcs the subsampling broke.
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            int i = y * sw + x;
            B.mask[i] = B.tmp[i] || (x > 0 && B.tmp[i - 1]) || (x < sw - 1 && B.tmp[i + 1]) ||
                        (y > 0 && B.tmp[i - sw]) || (y < sh - 1 && B.tmp[i + sw]);
        }
    // 8-connected two-pass CCL.
    int next = 1;
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            int i = y * sw + x;
            if (!B.mask[i]) { B.lab[i] = 0; continue; }
            int nb[4], nn = 0;
            if (x > 0 && B.lab[i - 1]) nb[nn++] = B.lab[i - 1];
            if (y > 0) {
                if (B.lab[i - sw]) nb[nn++] = B.lab[i - sw];
                if (x > 0 && B.lab[i - sw - 1]) nb[nn++] = B.lab[i - sw - 1];
                if (x < sw - 1 && B.lab[i - sw + 1]) nb[nn++] = B.lab[i - sw + 1];
            }
            if (!nn) { B.lab[i] = next; B.par[next] = next; next++; continue; }
            int m = nb[0];
            for (int k = 1; k < nn; k++) if (nb[k] < m) m = nb[k];
            B.lab[i] = m;
            for (int k = 0; k < nn; k++) {
                int ra = uf_find(B.par, m), rb = uf_find(B.par, nb[k]);
                if (ra != rb) B.par[ra > rb ? ra : rb] = ra < rb ? ra : rb;
            }
        }
    for (int l = 1; l < next; l++) { B.bx0[l] = sw; B.by0[l] = sh; B.bx1[l] = -1; B.by1[l] = -1; }
    for (int i = 0; i < n; i++) {
        if (!B.lab[i]) continue;
        int r = uf_find(B.par, B.lab[i]);
        int x = i % sw, y = i / sw;
        if (x < B.bx0[r]) B.bx0[r] = x;
        if (x > B.bx1[r]) B.bx1[r] = x;
        if (y < B.by0[r]) B.by0[r] = y;
        if (y > B.by1[r]) B.by1[r] = y;
    }
    int nc = 0;
    const int ew = fl->box_w / 2, eh = fl->box_h / 2;
    for (int l = 1; l < next && nc < kMaxCand; l++) {
        if (uf_find(B.par, l) != l || B.bx1[l] < 0) continue;
        int bw = B.bx1[l] - B.bx0[l] + 1, bh = B.by1[l] - B.by0[l] + 1;
        if (bw * 10 < ew * 7 || bw * 10 > ew * 14 || bh * 10 < eh * 7 || bh * 10 > eh * 14) continue;
        cand[nc][0] = x0 + (B.bx0[l] + B.bx1[l] + 1);
        cand[nc][1] = y0 + (B.by0[l] + B.by1[l] + 1);
        nc++;
    }
    return nc;
}

// AA draws its app bar on a near-black strip along one screen edge: left or
// right (rail) or bottom: the coolwalk design (cielo: see cielo_present).
// Anything else on the overlay (backup camera) has no such strip. Samples the
// middle half of each strip, `ix` px in from the side edges, `iy` from the bottom.
bool aa_chrome_present(const Source *s, int ix, int iy) {
    const int xs[2] = {ix, s->w - 1 - ix};
    for (int k = 0; k < 2; k++) {
        bool dark = true;
        for (int y = s->h / 4; y < s->h * 3 / 4 && dark; y += s->h / 16)
            dark = src_y(s, xs[k], y) <= 50;
        if (dark) return true;
    }
    bool dark = true;
    for (int x = s->w / 4; x < s->w * 3 / 4 && dark; x += s->w / 16)
        dark = src_y(s, x, s->h - 1 - iy) <= 50;
    return dark;
}

// Chroma of one pixel (the U, V shared by its UYVY pair), for the gate.
inline void src_uv(const Source *s, int x, int y, int *u, int *v) {
    const uint8_t *p = src_row(s, y) + (x & ~1) * 2;
    *u = p[0];
    *v = p[2];
}

// One sample of the cielo floating app bar: near-black (dark theme) or
// neutral near-white (light theme). 0 = neither, 1 = dark, 2 = light.
inline int cielo_bar_class(const Source *s, int x, int y) {
    const int l = src_y(s, x, y);
    if (l <= kCieloDarkMax) return 1;
    if (l < kCieloLightMin) return 0;
    int u, v;
    src_uv(s, x, y, &u, &v);
    return u - 128 <= kCieloChroma && 128 - u <= kCieloChroma && v - 128 <= kCieloChroma &&
           128 - v <= kCieloChroma ? 2 : 0;
}

// The floating app bar along one strip, sampled like the coolwalk strip
// (middle half, 8 samples): all but at most one dark, or all but at most one
// light (the selected-app marker can sit next to it). Stops at the second
// miss of both.
bool cielo_bar_strip(const Source *s, bool vertical, int at) {
    const int from = vertical ? s->h / 4 : s->w / 4, to = vertical ? s->h * 3 / 4 : s->w * 3 / 4;
    const int step = vertical ? s->h / 16 : s->w / 16;
    int miss_dark = 0, miss_light = 0;
    for (int p = from; p < to && (miss_dark <= 1 || miss_light <= 1); p += step) {
        const int c = vertical ? cielo_bar_class(s, at, p) : cielo_bar_class(s, p, s->h - 1 - at);
        miss_dark += c != 1;
        miss_light += c != 2;
    }
    return miss_dark <= 1 || miss_light <= 1;
}

// The cielo design: the map runs to the screen edges, the screen corners are
// masked black, and the app bar floats a few px in from one edge (left or
// right, or bottom), white or near-black with the theme. The camera and other
// overlay content have neither.
bool cielo_present(const Source *s, int ix, int iy) {
    const int c = kCieloCornerPx;
    if (src_y(s, c, c) > kCieloDarkMax || src_y(s, s->w - 1 - c, c) > kCieloDarkMax ||
        src_y(s, c, s->h - 1 - c) > kCieloDarkMax || src_y(s, s->w - 1 - c, s->h - 1 - c) > kCieloDarkMax)
        return false;
    return cielo_bar_strip(s, true, ix) || cielo_bar_strip(s, true, s->w - 1 - ix) ||
           cielo_bar_strip(s, false, iy);
}

// ---- AA density -------------------------------------------------------------
//
// The phone draws AA at the density (dpi) and pixel aspect ratio the attribute
// XML gives, so every size and position on the screen follows them: height
// with the density, width with the density over the par. Every flavor.conf
// and the gate insets are measured at kRefDensity, kRefPar and scaled to the
// one in use. Read once at start; SIGHUP reads it again (after the XML is
// changed).

struct Video {
    int  density = 0;              // 0: unknown, geometry used as written
    int  par     = 0;              // x 10^4
    char xml[64] = "";
    const char *why = "";          // why that XML
};

// App-bar gate sample insets (aa_chrome_present, cielo_present) at the
// density in use.
int g_gate_ix = kGateInset, g_gate_iy = kGateInset;
int g_cielo_ix = kCieloInset, g_cielo_iy = kCieloInset;

// A board-type input: 0 or 1, -1 if unreadable or anything else.
int read_gpio(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char c = 0;
    const ssize_t n = read(fd, &c, 1);
    close(fd);
    return n == 1 && (c == '0' || c == '1') ? c - '0' : -1;
}

// The XML jciAAPA loads (see kXmlPure).
const char *video_xml(bool wireless, const char **why) {
    if (wireless) { *why = "wireless = true"; return kXmlPure; }
    const int a = read_gpio(kGpioWcp1), b = read_gpio(kGpioWcp2);
    if (a >= 0 && b >= 0 && (a || b)) { *why = "WCP board"; return kXmlPure; }
    *why = "not a WCP board";
    return kXmlUcp;
}

// <tag>N</tag> inside the NUL-terminated block, or -1.
int xml_int(const char *block, const char *tag) {
    char open_tag[32];
    snprintf(open_tag, sizeof open_tag, "<%s>", tag);
    const char *p = strstr(block, open_tag);
    return p ? static_cast<int>(strtol(p + strlen(open_tag), nullptr, 10)) : -1;
}

// Density and par of the 800x480 <resolution> in the XML (comments skipped).
// Only the <par> inside that <resolution> counts; missing, it is kRefPar
// (the 800x480 panel's 10670).
void read_video(const char *xml_arg, bool wireless, Video *v) {
    *v = Video();
    const char *path = xml_arg ? xml_arg : video_xml(wireless, &v->why);
    if (xml_arg) v->why = "--xml";
    snprintf(v->xml, sizeof v->xml, "%s", path);
    static char buf[65536];
    FILE *f = fopen(path, "r");
    if (!f) {
        LOGW("%s (%s): %s; flavour geometry used as written", path, v->why, strerror(errno));
        return;
    }
    const size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    for (char *c = strstr(buf, "<!--"); c; c = strstr(c, "<!--")) {
        char *e = strstr(c + 4, "-->");
        const size_t len = e ? static_cast<size_t>(e + 3 - c) : strlen(c);
        memset(c, ' ', len);
        c += len;
    }
    for (char *r = strstr(buf, "<resolution>"); r; r = strstr(r, "<resolution>")) {
        char *e = strstr(r, "</resolution>");
        if (!e) break;
        *e = 0;
        int w = 0, h = 0;
        const char *val = strstr(r, "<value>");
        const int density = xml_int(r, "density"), par = xml_int(r, "par");
        r = e + 1;
        if (!val || sscanf(val + 7, " %dx%d", &w, &h) != 2 || w != kRefW || h != kRefH) continue;
        if (density < 0) break;
        if (density < 20 || density > 1000 || (par >= 0 && (par < 1000 || par > 100000))) {
            LOGW("%s: 800x480 density %d par %d out of range; flavour geometry used as written",
                 path, density, par);
            return;
        }
        v->density = density;
        v->par = par < 0 ? kRefPar : par;
        LOGD("AA density %d par %d, from %s (%s)", v->density, v->par, path, v->why);
        return;
    }
    LOGW("%s (%s): no 800x480 <resolution> with a <density>; flavour geometry used as written",
         path, v->why);
}

inline int iround(double d) { return static_cast<int>(lround(d)); }

// A position scaled from the nearer screen edge: AA lays its screen out from
// the edges, so a point in the right (bottom) half keeps its scaled distance
// from the right (bottom) edge.
inline int scale_pos(int p, double k, int ref) {
    return p * 2 < ref ? iround(p * k) : ref - iround((ref - p) * k);
}

// Height and width factors from kRefDensity, kRefPar to the density in use
// (1 if that is unknown).
void video_factors(const Video &v, double *sx, double *sy) {
    *sx = *sy = 1;
    if (v.density <= 0) return;
    *sy = static_cast<double>(v.density) / kRefDensity;
    *sx = *sy * kRefPar / v.par;
}

// The sign's geometry at the density in use, from the flavor.conf values. The
// tracked position is dropped: the sign is found again at the new size.
void scale_sign(Sign *s, const Video &v, double sx, double sy) {
    const Sign::Geo &g = s->conf;
    s->box_w = iround(g.box_w * sx);
    s->box_h = iround(g.box_h * sy);
    s->digit_h = iround(g.digit_h * sy);
    s->digit_pitch = iround(g.digit_pitch * sx);
    for (int a = 0; a < s->nanchors; a++) {
        s->anchors[a][0] = scale_pos(g.anchors[a][0], sx, kRefW);
        s->anchors[a][1] = scale_pos(g.anchors[a][1], sy, kRefH);
    }
    s->band[0] = scale_pos(g.band[0], sx, kRefW);
    s->band[1] = scale_pos(g.band[1], sy, kRefH);
    s->band[2] = scale_pos(g.band[2], sx, kRefW);
    s->band[3] = scale_pos(g.band[3], sy, kRefH);
    s->win_mx = iround(kWinMargin * sx);
    s->win_my = iround(kWinMargin * sy);
    s->have_last = false;
    s->last_read = false;
    s->search_wait = 0;
    s->search_miss = 0;
    s->usable = s->box_w + s->win_mx + 2 <= kMaxWin && s->box_h + s->win_my + 2 <= kMaxWin &&
                s->box_w >= 8 && s->box_h >= 8 && s->digit_h >= 4 && s->digit_pitch >= 2;
    if (!s->usable)
        LOGE("sign %s: size %dx%d, digit_h %d, digit_pitch %d at AA density %d par %d: out of range, "
             "not used", s->name, s->box_w, s->box_h, s->digit_h, s->digit_pitch, v.density, v.par);
    else if (sx != 1 || sy != 1)
        LOGD("sign %s: at AA density %d par %d: size %dx%d digit_h %d digit_pitch %d",
             s->name, v.density, v.par, s->box_w, s->box_h, s->digit_h, s->digit_pitch);
}

// Every sign and the gate insets at the density in use.
void apply_video(Sign *fl, int nfl, const Video &v) {
    double sx, sy;
    video_factors(v, &sx, &sy);
    for (int i = 0; i < nfl; i++) scale_sign(&fl[i], v, sx, sy);
    g_gate_ix = iround(kGateInset * sx) > 0 ? iround(kGateInset * sx) : 1;
    g_gate_iy = iround(kGateInset * sy) > 0 ? iround(kGateInset * sy) : 1;
    g_cielo_ix = iround(kCieloInset * sx) > 0 ? iround(kCieloInset * sx) : 1;
    g_cielo_iy = iround(kCieloInset * sy) > 0 ? iround(kCieloInset * sy) : 1;
}

bool design_present(const Source *s, int d) {
    return d == DESIGN_COOLWALK ? aa_chrome_present(s, g_gate_ix, g_gate_iy)
                               : cielo_present(s, g_cielo_ix, g_cielo_iy);
}

// The AA screen design on the overlay, -1 if none (not AA). Always checked in
// order, coolwalk first: the cielo check also passes on a coolwalk screen (its
// dark rail looks like a dark floating bar), so remembering cielo would keep
// it on a coolwalk screen. On cielo the coolwalk check stops after one sample
// per screen edge, so checking it first costs almost nothing. *last is the
// design seen last, for the log.
int detect_design(const Source *s, int *last) {
    for (int d = 0; d < DESIGN_N; d++) {
        if (!design_present(s, d)) continue;
        if (d != *last) LOGD("AA screen design: %s", kDesignName[d]);
        *last = d;
        return d;
    }
    return -1;
}

// Whether sign s is looked for on AA screen design d: a [section:<design>]
// on its design only; a plain [section] on any design it has none for.
inline bool sign_for_design(const Sign *s, int d) {
    return s->design == DESIGN_COOLWALK ? !(s->designs & (1u << d)) : s->design == d;
}

// ---- output helpers -------------------------------------------------------

bool write_ppm(const char *path, const uint8_t *rgb, int w, int h) {
    FILE *o = fopen(path, "wb");
    if (!o) return false;
    fprintf(o, "P6\n%d %d\n255\n", w, h);
    bool ok = fwrite(rgb, 1, static_cast<size_t>(w) * h * 3, o) == static_cast<size_t>(w) * h * 3;
    return fclose(o) == 0 && ok;
}

bool write_pgm(const char *path, const uint8_t *g, int w, int h) {
    FILE *o = fopen(path, "wb");
    if (!o) return false;
    fprintf(o, "P5\n%d %d\n255\n", w, h);
    bool ok = fwrite(g, 1, static_cast<size_t>(w) * h, o) == static_cast<size_t>(w) * h;
    return fclose(o) == 0 && ok;
}

// ---- keep: candidate templates, across reboots (debug builds) ---------------
//
// <dir>/<flavour>/<digit>_<n>.pgm (+ .ppm, the sign it came from): a digit
// read through a seed, at most kKeepPerDigit per digit. <dir>/<flavour>/
// unread_<n>.ppm (+ _d<k>_<digit|x>.pgm): a sign that stayed unreadable, at
// most kKeepUnread. Taken slots are counted on disk, so the limits hold
// across reboots and free up when the files are collected.

const int kKeepPerDigit = 3;
const int kKeepUnread   = 10;

struct Keep {
    const char *dir = nullptr;
    uint8_t cand[kMaxDigits][kDW * kDH];           // unreadable sign seen last tick
    int     cand_n = 0;
    uint8_t last[kMaxDigits][kDW * kDH];           // unreadable sign kept last
    int     last_n = 0;
};

// <dir>/<flavour> for a sign named "<flavour>/<section>", created if needed.
bool keep_dir(const Keep *k, const Sign *s, char *out, size_t n) {
    char fl[64];
    snprintf(fl, sizeof fl, "%s", s->name);
    char *sl = strchr(fl, '/');
    if (sl) *sl = 0;
    mkdir(k->dir, 0755);
    snprintf(out, n, "%s/%s", k->dir, fl);
    return mkdir(out, 0755) == 0 || errno == EEXIST;
}

// First free <dir>/<prefix>_<n>.<ext>, n = 1..max; 0 when all are taken.
int keep_slot(const char *dir, const char *prefix, const char *ext, int max) {
    for (int i = 1; i <= max; i++) {
        char p[600];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s_%d.%s", dir, prefix, i, ext);
        if (stat(p, &st) != 0) return i;
    }
    return 0;
}

// A newly committed value: keep each digit that was read through a seed.
void keep_read(Keep *k, const Sign *s, const Result *r) {
    char dir[512], p[600];
    for (int i = 0; i < r->ndig; i++) {
        int d = r->digits[i] - '0';
        if (!(s->seed_digits & (1 << d))) continue;
        char pre[12];
        snprintf(pre, sizeof pre, "%d", d);
        int slot;
        if (!keep_dir(k, s, dir, sizeof dir) || !(slot = keep_slot(dir, pre, "pgm", kKeepPerDigit)))
            continue;
        snprintf(p, sizeof p, "%s/%d_%d.pgm", dir, d, slot);
        if (!write_pgm(p, r->patch[i], kDW, kDH)) continue;
        snprintf(p, sizeof p, "%s/%d_%d.ppm", dir, d, slot);
        write_ppm(p, r->rgb, r->ww, r->wh);
        LOGD("kept %s/%d_%d.pgm: '%d' of %d, read through a seed", dir, d, slot, d, r->value);
    }
}

// An unreadable sign: kept once it shows the same digits two ticks running,
// and not again while it stays the same sign.
void keep_unread(Keep *k, const Sign *s, const Result *r) {
    if (r->ndig == 0) { k->cand_n = 0; return; }
    bool steady = k->cand_n && same_digits(r->patch, r->ndig, k->cand, k->cand_n);
    memcpy(k->cand, r->patch, sizeof k->cand);
    k->cand_n = r->ndig;
    if (!steady || (k->last_n && same_digits(r->patch, r->ndig, k->last, k->last_n))) return;
    memcpy(k->last, r->patch, sizeof k->last);
    k->last_n = r->ndig;
    char dir[512], p[600];
    int slot;
    if (!keep_dir(k, s, dir, sizeof dir) || !(slot = keep_slot(dir, "unread", "ppm", kKeepUnread)))
        return;
    snprintf(p, sizeof p, "%s/unread_%d.ppm", dir, slot);
    if (!write_ppm(p, r->rgb, r->ww, r->wh)) return;
    for (int i = 0; i < r->ndig; i++) {
        snprintf(p, sizeof p, "%s/unread_%d_d%d_%c.pgm", dir, slot, i,
                 r->digits[i] == '?' ? 'x' : r->digits[i]);
        write_pgm(p, r->patch[i], kDW, kDH);
    }
    LOGD("kept %s/unread_%d.ppm: digits '%s'", dir, slot, r->digits);
}

// Full displayed frame -> PPM. Touches the whole (uncached) page: rare, opt-in.
bool snap_frame(const Source *s, const char *path) {
    uint8_t *rgb = static_cast<uint8_t *>(malloc(static_cast<size_t>(s->w) * s->h * 3));
    uint8_t *raw = static_cast<uint8_t *>(malloc(static_cast<size_t>(s->w) * 2));
    if (!rgb || !raw) { free(rgb); free(raw); return false; }
    for (int y = 0; y < s->h; y++) {
        int x0 = 0, w = s->w;
        src_rect(s, &x0, y, &w, 1, raw, rgb + static_cast<size_t>(y) * s->w * 3);
    }
    bool ok = write_ppm(path, rgb, s->w, s->h);
    free(rgb);
    free(raw);
    return ok;
}

// ---- libpatch.conf ----------------------------------------------------------

struct Conf {
    bool enabled = false;
    bool wireless = false;         // which attribute XML jciAAPA loads (video_xml)
    char flavors[128] = "";        // tried first, in this order; the rest follow
};

void conf_key(const char *key, const char *val, void *ud) {
    Conf *c = static_cast<Conf *>(ud);
    if (!strcasecmp(key, "aa_speed_limit")) {
        c->enabled = libpatch_config::parse_bool(val, false);
        if (!c->enabled && libpatch_config::parse_bool(val, true))
            LOGW("aa_speed_limit = '%s' is not true/false, treated as false", val);
    }
    else if (!strcasecmp(key, "aa_speed_limit_flavors"))
        snprintf(c->flavors, sizeof c->flavors, "%s", val);
    else if (!strcasecmp(key, "wireless"))
        c->wireless = libpatch_config::parse_bool(val, c->wireless);
}

// libpatch.conf read with the shims' own parser, so the reader and the shims
// always agree on what is set. Only the aa_speed_limit keys and wireless
// matter here.
void read_conf(const char *path, Conf *c) {
    if (!libpatch_config::parse_file(path, conf_key, c))
        LOGW("config %s not readable (%s), aa_speed_limit stays false", path, strerror(errno));
}

// Two signs of the same flavour ("<flavour>/..." names).
bool same_flavour(const Sign *a, const Sign *b) {
    const char *sa = strchr(a->name, '/'), *sb = strchr(b->name, '/');
    const size_t la = sa ? static_cast<size_t>(sa - a->name) : strlen(a->name);
    const size_t lb = sb ? static_cast<size_t>(sb - b->name) : strlen(b->name);
    return la == lb && !memcmp(a->name, b->name, la);
}

// The priority line of a flavour's flavor.conf (before its first section);
// lower runs first, 100 if absent. -1 if the flavour is not installed.
int flavour_priority(const char *data, const char *flavour) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s/flavor.conf", data, flavour);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int prio = 100;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[') break;
        int v;
        if (sscanf(p, "priority = %d", &v) == 1) prio = v;
    }
    fclose(f);
    return prio;
}

// Every installed flavour (a folder with a flavor.conf), by priority, then
// name. Writes "name(prio),..." to desc for the log.
void installed_flavours(const char *data, char *list, size_t list_sz, char *desc, size_t desc_sz) {
    struct Fl { char name[64]; int prio; } fls[16];
    int n = 0;
    list[0] = desc[0] = 0;
    DIR *d = opendir(data);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != nullptr && n < 16) {
        const size_t len = strlen(e->d_name);
        if (e->d_name[0] == '.' || len >= sizeof fls[0].name) continue;
        const int prio = flavour_priority(data, e->d_name);
        if (prio < 0) continue;
        memcpy(fls[n].name, e->d_name, len + 1);
        fls[n++].prio = prio;
    }
    closedir(d);
    for (int i = 1; i < n; i++)     // insertion sort: priority, then name
        for (int j = i; j > 0 && (fls[j].prio < fls[j - 1].prio ||
                                  (fls[j].prio == fls[j - 1].prio && strcmp(fls[j].name, fls[j - 1].name) < 0)); j--) {
            Fl t = fls[j]; fls[j] = fls[j - 1]; fls[j - 1] = t;
        }
    size_t lo = 0, dout = 0;
    for (int i = 0; i < n; i++) {
        lo += snprintf(list + lo, lo < list_sz ? list_sz - lo : 0, "%s%s", i ? "," : "", fls[i].name);
        dout += snprintf(desc + dout, dout < desc_sz ? desc_sz - dout : 0, "%s%s(%d)", i ? ", " : "",
                         fls[i].name, fls[i].prio);
    }
}

// Next entry of a comma-separated list, trimmed; false once the list is done.
bool next_entry(const char *&p, char *tok, size_t tok_sz) {
    while (*p == ',' || *p == ' ' || *p == '\t') p++;
    if (!*p) return false;
    const char *end = strchr(p, ',');
    if (!end) end = p + strlen(p);
    size_t len = static_cast<size_t>(end - p);
    while (len && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
    if (len >= tok_sz) len = tok_sz - 1;
    memcpy(tok, p, len);
    tok[len] = 0;
    p = end;
    return true;
}

// Appends name to the comma-separated out unless it is already there.
void add_flavour(char *out, size_t out_sz, const char *name) {
    char tok[64];
    for (const char *p = out; next_entry(p, tok, sizeof tok);)
        if (!strcmp(tok, name)) return;
    const size_t o = strlen(out);
    if (o + 1 < out_sz) snprintf(out + o, out_sz - o, "%s%s", o ? "," : "", name);
}

// The flavours to run: the configured list in its order, then every other
// installed flavour, so one added later runs without editing the list.
void ordered_flavours(const char *configured, const char *installed, char *out, size_t out_sz) {
    char tok[64];
    out[0] = 0;
    for (const char *p = configured; next_entry(p, tok, sizeof tok);) add_flavour(out, out_sz, tok);
    for (const char *p = installed; next_entry(p, tok, sizeof tok);) add_flavour(out, out_sz, tok);
}

// ---- limit -> blmjciaapa (nav16 socket) -------------------------------------

int g_tx_fd = -1;

// True if the datagram was accepted; refused just means no AA session is up.
// The unit is left to the shim (0).
bool send_limit(int limit) {
    if (g_tx_fd < 0) {
        g_tx_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (g_tx_fd < 0) return false;
    }
    uint8_t buf[sizeof(AaNav16Hdr) + 2 + sizeof(AaSpeedLimitPayload)];
    AaNav16Hdr hdr;
    hdr.magic = AA_NAV16_MAGIC;
    hdr.version = AA_NAV16_VERSION;
    hdr.reserved = 0;
    hdr.len = 2 + sizeof(AaSpeedLimitPayload);
    memcpy(buf, &hdr, sizeof hdr);
    buf[sizeof hdr] = static_cast<uint8_t>(AA_NAV16_MSG_SPEED_LIMIT >> 8);
    buf[sizeof hdr + 1] = static_cast<uint8_t>(AA_NAV16_MSG_SPEED_LIMIT & 0xFF);
    AaSpeedLimitPayload p;
    p.limit = static_cast<uint8_t>(limit > 0 ? limit : 0);
    p.unit = 0;
    memcpy(buf + sizeof hdr + 2, &p, sizeof p);
    struct sockaddr_un addr;
    socklen_t alen;
    aa_nav16_fill_addr(addr, alen);
    return sendto(g_tx_fd, buf, sizeof buf, MSG_DONTWAIT, reinterpret_cast<struct sockaddr *>(&addr),
                  alen) == static_cast<ssize_t>(sizeof buf);
}

// The folder the running binary is in, without the trailing '/' ("" for /).
// False if /proc/self/exe cannot be read or the path does not fit.
bool exe_dir(char *out, size_t sz) {
    char buf[512];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0 || n >= static_cast<ssize_t>(sizeof buf - 1)) return false;
    buf[n] = '\0';
    char *slash = strrchr(buf, '/');
    if (!slash) return false;
    *slash = '\0';
    return snprintf(out, sz, "%s", buf) < static_cast<int>(sz);
}

// <dir>/<name> in out if it exists and is a directory (want_dir) or a
// regular file (!want_dir).
bool local_path(const char *dir, const char *name, bool want_dir, char *out, size_t sz) {
    if (snprintf(out, sz, "%s/%s", dir, name) >= static_cast<int>(sz)) return false;
    struct stat st;
    if (stat(out, &st) != 0) return false;
    return want_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode);
}

void usage() {
    fprintf(stderr,
        "aa_splimit - read the Android Auto speed limit off the screen\n"
        "With no options it runs as installed: settings from libpatch.conf, flavours\n"
        "from %s.\n"
        "A libpatch.conf or speed_limit/ folder next to the binary is used before the\n"
        "defaults below, each on its own (for a copy run from another folder).\n"
        "--flavor, --once and --raw also run with aa_speed_limit = false.\n"
        "  --conf FILE     libpatch.conf to read (default %s)\n"
        "  --data DIR      flavour directory (default %s)\n"
        "  --flavor LIST   flavours to run, overriding the config\n"
        "  --once          one look at the screen: print what is read, exit\n"
        "  --raw FILE      as --once, on a %dx%d UYVY frame from FILE\n"
        "  --harvest DIR   save sign windows and digit patches (up to %d signs)\n"
        "  --snap DIR      save full frames, every %d s (up to %d, ~1.2 MB each)\n"
        "  --xml FILE      AA attribute XML to take the density from (default: the one\n"
        "                  jciAAPA loads, %s or %s)\n"
        "SIGHUP reads the AA density again (not in --once, --raw, --flavor,\n"
        "--harvest or --snap runs: there it ends the run).\n",
        kDataDir, kConfPath, kDataDir, kRawW, kRawH, kHarvestMax, kSnapEveryMs / 1000, kSnapMax,
        kXmlPure, kXmlUcp);
}

void log_line(char level, const char *fmt, ...) {
    const int prio = level == 'C' ? LOG_CRIT : level == 'E' ? LOG_ERR
                   : level == 'W' ? LOG_WARNING : LOG_DEBUG;
    va_list ap;
    va_start(ap, fmt);
    vsyslog(prio, fmt, ap);
    va_end(ap);
}

}  // namespace

int main(int argc, char **argv) {
    const char *conf_path = nullptr, *data = nullptr, *flavor_arg = nullptr;
    const char *raw = nullptr, *harvest = nullptr, *snapdir = nullptr, *xml = nullptr;
    bool once = false;
    // Unknown options are ignored, never fatal: a stale manifest entry must
    // not stop the boot-started reader. A following non-option word is taken
    // as the unknown option's value.
    const char *ignored[8];
    int n_ignored = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const bool more = i + 1 < argc;
        if (!strcmp(a, "--conf") && more) conf_path = argv[++i];
        else if (!strcmp(a, "--data") && more) data = argv[++i];
        else if (!strcmp(a, "--flavor") && more) flavor_arg = argv[++i];
        else if (!strcmp(a, "--once")) once = true;
        else if (!strcmp(a, "--raw") && more) raw = argv[++i];
        else if (!strcmp(a, "--harvest") && more) harvest = argv[++i];
        else if (!strcmp(a, "--snap") && more) snapdir = argv[++i];
        else if (!strcmp(a, "--xml") && more) xml = argv[++i];
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else {
            if (n_ignored < static_cast<int>(sizeof ignored / sizeof *ignored)) ignored[n_ignored++] = a;
            if (a[0] == '-' && more && argv[i + 1][0] != '-') i++;
        }
    }
    if (raw) once = true;
    // A hand-started test run (--once, --raw, --flavor) leaves the HUD and
    // the keep folder to the boot-started reader; --once also prints its log
    // lines on stderr. --harvest and --snap only add saving to a normal run.
    const bool diag = once || flavor_arg;
    // SIGHUP re-reads the AA density in the boot-started reader only. A run
    // started by hand (test, --harvest, --snap) keeps the default, so it ends
    // with the session that started it.
    signal(SIGHUP, diag || harvest || snapdir ? SIG_DFL : on_hup);
    openlog("aa_splimit", LOG_PID | (once ? LOG_PERROR : 0), LOG_USER);
    for (int k = 0; k < n_ignored; k++) LOGW("ignoring unknown option '%s' (see aa_splimit -h)", ignored[k]);

    // Without --conf / --data, a libpatch.conf and a speed_limit/ folder next
    // to the binary come first, each on its own, so a copy run from another
    // folder uses its own files. Installed, they are the default paths anyway.
    {
        static char local_conf[256], local_data[256];   // longer: the defaults
        char dir[256];
        const bool have_dir = (!conf_path || !data) && exe_dir(dir, sizeof dir);
        if (!conf_path)
            conf_path = have_dir && local_path(dir, "libpatch.conf", false, local_conf, sizeof local_conf)
                      ? local_conf : kConfPath;
        if (!data)
            data = have_dir && local_path(dir, "speed_limit", true, local_data, sizeof local_data)
                 ? local_data : kDataDir;
        LOGD("conf %s, data %s", conf_path, data);
    }

    Conf conf;
    read_conf(conf_path, &conf);
    if (!conf.enabled && !flavor_arg && !once) {
        LOGD("aa_speed_limit is false, exiting");
        return 0;
    }
    // --flavor runs exactly its list; otherwise the configured ones go first
    // and every other installed flavour follows.
    const char *flavors = flavor_arg;
    char installed[256], installed_desc[320], ordered[320];
    if (!flavors) {
        installed_flavours(data, installed, sizeof installed, installed_desc, sizeof installed_desc);
        LOGD("flavours installed: %s", installed[0] ? installed_desc : "none");
        ordered_flavours(conf.flavors, installed, ordered, sizeof ordered);
        flavors = ordered;
    }

    setpriority(PRIO_PROCESS, 0, 19);
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    const bool idle = sched_setscheduler(0, SCHED_IDLE, &sp) == 0;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    LOGD("start: %s, flavours %s", idle ? "SCHED_IDLE" : "nice 19", flavors);

    // Signs of every listed flavour, in order.
    static Sign fl[kMaxSigns];
    int nfl = 0;
    {
        char list[320];
        snprintf(list, sizeof list, "%s", flavors);
        for (char *tok = strtok(list, ","); tok; tok = strtok(nullptr, ",")) {
            while (*tok == ' ') tok++;
            trim(tok);
            if (nfl == kMaxSigns) { LOGW("flavour %s: no room (%d signs in all), skipped", tok, kMaxSigns); continue; }
            const int n = load_flavour(data, tok, &fl[nfl], kMaxSigns - nfl);
            if (n == -2) { LOGE("flavour %s: bad flavor.conf, skipped", tok); continue; }
            if (n == -1) { LOGW("flavour %s not installed, skipped", tok); continue; }
            nfl += n;
        }
    }
    // Nothing to read: a restart cannot fix that, so exit 0 (no retries).
    if (!nfl) { LOGE("no usable flavour under %s", data); return 0; }

    // The AA density, once; again only on SIGHUP.
    Video video;
    read_video(xml, conf.wireless, &video);
    apply_video(fl, nfl, video);

    Source src;
    if (raw ? !src_open_raw(&src, raw, kRawW, kRawH) : !src_open_fb(&src)) return 1;
    if (harvest) mkdir(harvest, 0755);
    if (snapdir) mkdir(snapdir, 0755);

    // Debug builds keep candidate templates across reboots (see Keep).
    static Keep keep;
    char keep_dir_path[512];
    snprintf(keep_dir_path, sizeof keep_dir_path, "%s/new", data);
    if (LOG_LEVEL <= LOG_LEVEL_DEBUG && !diag) keep.dir = keep_dir_path;

    static Result res[kMaxSigns];
    static uint8_t held_patch[kMaxDigits][kDW * kDH];   // digits of the committed sign
    static Result alt;                                   // a second look at the anchors
    int held_ndig = 0;
    int committed = -1, cand = -1, cand_n = 0;
    int lock = 0;                                        // flavour tried first (a sign of it)
    int lock_cand = -1, lock_n = 0;                      // another flavour reading in a row
    int last_design = -1;                                // AA screen design seen last
    int sent_value = -2;
    bool send_ok = true;
    int interval = kIntervalMs;
    bool quick = false;                                  // last sleep was kConfirmMs
    int harvested = 0, last_hv_value = -2, snapped = 0;
    uint64_t last_read = 0, last_sign = 0, last_send = 0, last_harvest = 0, last_snap = 0;
    uint64_t gov_start = now_ms(), gov_cpu = cpu_us(), last_stat = gov_start;
    uint64_t ticks = 0, skipped = 0, searches = 0, work_us = 0, max_us = 0, gate_fail = 0, hidden = 0;
    struct rusage ru0;
    getrusage(RUSAGE_SELF, &ru0);

    while (!g_stop) {
        if (g_reload) {
            g_reload = 0;
            Conf c;                              // only for wireless: which XML
            read_conf(conf_path, &c);
            read_video(xml, c.wireless, &video);
            apply_video(fl, nfl, video);
            LOGD("reloaded the AA density: %d par %d", video.density, video.par);
        }
        const uint64_t t0 = cpu_us();
        g_tick++;                                        // the band grid is stale

        // Only look at the overlay while it is shown with AA on it.
        const bool visible = src_visible(&src) && src_tick(&src);
        bool gate = false;
        int design = -1;
        if (visible) {
            ticks++;
            design = detect_design(&src, &last_design);
            gate = design >= 0;
            if (!gate) gate_fail++;
        } else {
            hidden++;
        }

        const Result *pick = nullptr, *ring_only = nullptr;
        const Sign *pick_fl = nullptr, *ring_fl = nullptr;
        int pick_f = -1;
        if (gate) {
            // The locked flavour's signs first, then the rest in the
            // configured order: a later one only gets a sign every earlier
            // one fails to read.
            int order[kMaxSigns], no = 0;
            for (int f = 0; f < nfl; f++)
                if (same_flavour(&fl[f], &fl[lock])) order[no++] = f;
            for (int f = 0; f < nfl; f++)
                if (!same_flavour(&fl[f], &fl[lock])) order[no++] = f;
            for (int i = 0; i < no; i++) {
                const int f = order[i];
                Sign *F = &fl[f];
                // Out of range at this density, or another AA design's.
                if (!F->usable || !sign_for_design(F, design)) continue;
                Result *R = &res[f];
                int st = ST_NONE;
                uint32_t hash = 0;
                const bool was_tracking = F->have_last && F->last_read;
                if (F->have_last) {
                    st = verify_at(&src, F, F->last_cx, F->last_cy, R, true, &hash);
                    if (st < 0) { skipped++; st = ST_READ; }
                }
                // A tracked sign that no longer reads: try the anchors too, in
                // case the tracked centre is off; only a read replaces it.
                for (int a = 0; st == ST_RING && a < F->nanchors; a++) {
                    if (verify_at(&src, F, F->anchors[a][0], F->anchors[a][1], &alt, false,
                                  nullptr) == ST_READ) {
                        *R = alt;
                        st = ST_READ;
                    }
                }
                for (int a = 0; st == ST_NONE && a < F->nanchors; a++)
                    st = verify_at(&src, F, F->anchors[a][0], F->anchors[a][1], R, false, &hash);
                // Search at once when a read sign moves (layout change, the
                // speed box resizing); while nothing is found, every few ticks,
                // backing off up to 4x that while the searches stay empty.
                if (st == ST_NONE) {
                    if (F->search_wait > 0 && !was_tracking) {
                        F->search_wait--;
                    } else {
                        searches++;
                        int c[kMaxCand][2];
                        const int nc = band_search(&src, F, c);
                        for (int k = 0; st == ST_NONE && k < nc; k++)
                            st = verify_at(&src, F, c[k][0], c[k][1], R, false, &hash);
                        if (st == ST_NONE && F->search_miss < 2) F->search_miss++;
                        F->search_wait = (kSearchEvery << F->search_miss) - 1;
                    }
                }
                if (st == ST_NONE) {
                    F->have_last = false;
                    R->status = ST_NONE;
                    continue;
                }
                F->search_miss = 0;
                F->search_wait = 0;
                // Track the sign; hash the window at the fitted centre so the
                // next tick's unchanged-skip compares like with like (no skip
                // if that window leaves the screen).
                if (!(F->have_last && F->last_cx == R->cx && F->last_cy == R->cy)) {
                    int wx, wy, ww, wh;
                    hash = sign_window(&src, F, R->cx, R->cy, &wx, &wy, &ww, &wh)
                               ? src_rect(&src, &wx, wy, &ww, wh, g_win.raw, nullptr) : 0;
                }
                F->have_last = true;
                F->last_read = st == ST_READ;
                F->last_cx = R->cx;
                F->last_cy = R->cy;
                F->last_hash = st == ST_READ ? hash : 0;
                if (st == ST_READ) {
                    pick = R;
                    pick_fl = F;
                    pick_f = f;
                    break;
                }
                if (!ring_only) {
                    ring_only = R;
                    ring_fl = F;
                }
            }
        }
        // The lock stays while its flavour reads; it moves only to a flavour
        // that reads kCommitReads times in a row, so one stray read by
        // another flavour does not take it.
        if (pick_f >= 0 && !same_flavour(&fl[pick_f], &fl[lock])) {
            if (lock_cand >= 0 && same_flavour(&fl[pick_f], &fl[lock_cand])) lock_n++;
            else { lock_cand = pick_f; lock_n = 1; }
            if (lock_n >= kCommitReads) {
                LOGD("flavour lock: %s -> %s", fl[lock].name, fl[pick_f].name);
                lock = pick_f;
                lock_cand = -1;
                lock_n = 0;
            }
        } else {
            lock_cand = -1;
            lock_n = 0;
        }

        const uint64_t now = now_ms();
        const int raw_value = pick ? pick->value : -1;
        if (pick || ring_only) last_sign = now;
        if (pick) {
            last_read = now;
            if (raw_value == cand) cand_n++;
            else { cand = raw_value; cand_n = 1; }
            if (cand_n >= kCommitReads && committed != cand) {
                committed = cand;
                LOGD("LIMIT %d  sign=%s conf=%.2f at=(%d,%d)", committed, pick_fl->name,
                     pick->conf, pick->cx, pick->cy);
                if (keep.dir) keep_read(&keep, pick_fl, pick);
            }
            if (committed == raw_value) {
                memcpy(held_patch, pick->first_patch, sizeof held_patch);
                held_ndig = pick->first_ndig;
            }
            keep.cand_n = 0;
        } else {
            cand = -1;
            cand_n = 0;
            const bool same_sign = committed != -1 && ring_only &&
                same_digits(ring_only->patch, ring_only->ndig, held_patch, held_ndig);
            if (keep.dir && ring_only && !same_sign) keep_unread(&keep, ring_fl, ring_only);
            else keep.cand_n = 0;
            // The committed sign, still there but momentarily unreadable,
            // keeps the value; it clears once the sign is gone, stays
            // unreadable, or an unreadable sign shows different digits.
            const bool gone = now - last_sign >= static_cast<uint64_t>(kClearMs) ||
                              (ring_only && ring_only->ndig > 0 && !same_sign) ||
                              now - last_read >= static_cast<uint64_t>(kHoldMs);
            if (committed != -1 && gone) {
                committed = -1;
                LOGD("LIMIT none (%s)", !visible ? "AA video not shown" : !gate ? "AA not on overlay"
                                        : ring_only ? "sign unreadable" : "no sign");
            }
        }

        // To blmjciaapa: on change at once, otherwise a periodic repeat; a
        // send nobody received is retried on the next tick.
        if (!diag && (committed != sent_value || now - last_send >= static_cast<uint64_t>(kRepeatMs))) {
            const bool ok = send_limit(committed > 0 ? committed : 0);
            if (ok != send_ok)
                LOGD("send: %s", ok ? "blmjciaapa receiving"
                                    : "no receiver (no AA session, or aa_speed_limit off in the shim)");
            send_ok = ok;
            sent_value = ok ? committed : -2;   // -2: never a value, so a failed repeat is retried too
            last_send = now;
        }

        // --harvest: new values, and unreadable signs (rate limited).
        const Result *hv = pick ? pick : ring_only;
        const Sign *hf = pick ? pick_fl : ring_fl;
        if (harvest && hv && harvested < kHarvestMax &&
            ((pick && raw_value != last_hv_value) ||
             (!pick && now - last_harvest >= static_cast<uint64_t>(kHarvestGapMs)))) {
            char p[512], tag[48];
            snprintf(tag, sizeof tag, "%s", hf->name);
            for (char *c = tag; *c; c++) if (*c == '/' || *c == ':') *c = '-';
            snprintf(p, sizeof p, "%s/%04d_%s_%s.ppm", harvest, harvested, tag, pick ? "read" : "unk");
            write_ppm(p, hv->rgb, hv->ww, hv->wh);
            for (int k = 0; k < hv->ndig; k++) {
                snprintf(p, sizeof p, "%s/%04d_%s_d%d_%c.pgm", harvest, harvested, tag, k,
                         hv->digits[k] == '?' ? 'x' : hv->digits[k]);
                write_pgm(p, hv->patch[k], kDW, kDH);
            }
            LOGD("harvest %04d: %s digits '%s' conf=%.2f", harvested, pick ? "read" : "unreadable",
                 hv->digits, hv->conf);
            harvested++;
            last_harvest = now;
            last_hv_value = pick ? raw_value : -2;
        }
        if (snapdir && visible && snapped < kSnapMax &&
            (last_snap == 0 || now - last_snap >= static_cast<uint64_t>(kSnapEveryMs))) {
            char p[512];
            snprintf(p, sizeof p, "%s/frame_%03d.ppm", snapdir, snapped);
            if (snap_frame(&src, p)) { LOGD("snap %s", p); snapped++; }
            last_snap = now;
        }

        const uint64_t dt = cpu_us() - t0;
        if (visible) {
            work_us += dt;
            if (dt > max_us) max_us = dt;
        }
        if (once) {
            const Result *r = pick ? pick : ring_only;
            printf("tick: %s raw=%d digits='%s' conf=%.2f at=(%d,%d) %.2f ms\n",
                   !visible ? "hidden" : !gate ? "gate-fail" : pick ? "read" : ring_only ? "ring" : "none",
                   raw_value, r ? r->digits : "", r ? r->conf : 0.0f, r ? r->cx : 0, r ? r->cy : 0,
                   dt / 1000.0);
            break;
        }

        // CPU cap: every 10 s, poll slower while the own CPU share is above
        // the cap, and faster again once twice the rate stays under it.
        if (now - gov_start >= 10000) {
            const uint64_t c = cpu_us();
            const double share = 100.0 * (c - gov_cpu) / 1000.0 / (now - gov_start);
            if (share > kMaxCpuPct && interval < kMaxIntervalMs) {
                interval *= 2;
                LOGD("cpu %.2f%% > %.2f%%, interval now %d ms", share, kMaxCpuPct, interval);
            } else if (share < kMaxCpuPct / 2 && interval > kIntervalMs) {
                interval /= 2;
            }
            gov_start = now;
            gov_cpu = c;
        }

        if (now - last_stat >= static_cast<uint64_t>(kStatsMs)) {
            struct rusage ru;
            getrusage(RUSAGE_SELF, &ru);
            const double cpu = (ru.ru_utime.tv_sec - ru0.ru_utime.tv_sec + ru.ru_stime.tv_sec - ru0.ru_stime.tv_sec) +
                               (ru.ru_utime.tv_usec - ru0.ru_utime.tv_usec + ru.ru_stime.tv_usec - ru0.ru_stime.tv_usec) / 1e6;
            LOGD("stats: %llu ticks, %llu hidden, %llu unchanged-skip, %llu searches, %llu gate-fail, "
                 "%llu flips, cpu per tick avg %.2f ms max %.2f ms, cpu %.3f%%",
                 static_cast<unsigned long long>(ticks), static_cast<unsigned long long>(hidden),
                 static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(searches),
                 static_cast<unsigned long long>(gate_fail), static_cast<unsigned long long>(src.flips),
                 ticks ? work_us / 1000.0 / ticks : 0.0, max_us / 1000.0,
                 100.0 * cpu / ((now - last_stat) / 1000.0));
            ru0 = ru;
            last_stat = now;
            ticks = hidden = skipped = searches = gate_fail = work_us = max_us = 0;
        }
        // A new value is confirmed by the next read, so take that one soon
        // (not twice in a row: reads that keep changing poll at the interval).
        quick = !quick && visible && cand != -1 && cand != committed;
        const int sleep_ms = !visible ? kHiddenPollMs : quick ? kConfirmMs : interval;
        struct timespec ts = {sleep_ms / 1000, static_cast<long>(sleep_ms % 1000) * 1000000L};
        nanosleep(&ts, nullptr);
    }
    if (!diag) send_limit(0);   // hand the HUD back to the OEM limit
    src_close(&src);
    LOGD("stop (limit %d)", committed);
    return 0;
}
