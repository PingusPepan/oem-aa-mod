// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Current country and TSR nav-ready — see tsr_nav.h.

#define LOG_TAG "TSR"
#include "../log.h"
#include "tsr_nav.h"
#include "country_db.h"
#include "tsr_position.h"
#include "../oem/libjcisettings.h"
#include "../oem/libjcivbsnaviclient.h"
#include "common/aa_nav16_msg.h"
#include "common/config.h"
#include "common/thread_util.h"

#include <atomic>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace {

constexpr int kPassSec       = 15;   // country refresh
constexpr int kSignalSec     = 60;   // nav-ready re-sent this often, and on a change
constexpr int kRequestFails  = 3;    // position requests refused in a row: reconnect
constexpr int kMaxBackoff    = 16;   // passes between reconnects at most (4 min)

constexpr uint8_t kFrcUnknown = 31;   // functional road class

// The OEM nav engine; it only runs with the nav SD card.
constexpr char kNngPath[] = "/data/navi/jci-linux_imx6_volans-release";

// Country borders, next to this library.
constexpr char kBorderFile[] = "speed_limit/countries.bin";

// The car's market (System tree, blm_settings-system.xml). The distance-unit
// setting next to it is not used: it keeps its default (miles) on km/h cars.
constexpr char    kDestinationKey[] = "com/jci/blm/settings/SystemSettings/Destination";
constexpr int16_t kDestNA = 2, kDestUK = 4;   // 1 JP, 3 EU, 5 AU, ... 12 CA

std::atomic<bool> g_mph{false};

pthread_t g_thread = 0;
void     *g_conn   = nullptr;

time_t now_sec()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

void sleep_sec(int sec)
{
    struct timespec ts = {sec, 0};
    while (nanosleep(&ts, &ts) != 0) {}
}

// "-0.50000" style, sign kept for values between -1 and 0.
void fmt_e5(int32_t v, char *out, size_t n)
{
    const int64_t a = v < 0 ? -static_cast<int64_t>(v) : v;
    snprintf(out, n, "%s%lld.%05lld", v < 0 ? "-" : "", static_cast<long long>(a / 100000),
             static_cast<long long>(a % 100000));
}

void dbus_error_cb(void *, void *)
{
    LOGW("tsr: service-bus connection error (non-fatal)");
}

bool nng_running()
{
    DIR *d = opendir("/proc");
    if (d == nullptr) return false;
    bool found = false;
    struct dirent *e;
    while (!found && (e = readdir(d)) != nullptr) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char path[300], cmd[64];
        snprintf(path, sizeof path, "/proc/%s/cmdline", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, cmd, sizeof cmd - 1);
        close(fd);
        if (n <= 0) continue;
        cmd[n] = '\0';
        found = strncmp(cmd, kNngPath, sizeof kNngPath - 1) == 0;
    }
    closedir(d);
    return found;
}

// The car's market, read once at start, sets the unit until the first fix:
// mph for a US or UK car, km/h otherwise or when it is not readable.
void boot_unit()
{
    void   *reg  = nullptr;
    int16_t dest = 0;
    int rc = SETTINGS_Registry_openDefault(&reg);
    if (rc == 0 && reg == nullptr) rc = -1;
    if (rc == 0) rc = SETTINGS_Registry_getS16(reg, kRegistrySystem, kDestinationKey, &dest);
    if (rc != 0) {
        LOGW("tsr: car market not readable (rc %d), km/h until the first fix", rc);
        return;
    }
    const bool mph = dest == kDestNA || dest == kDestUK;
    g_mph.store(mph, std::memory_order_relaxed);
    LOGD("tsr: car destination %d: %s until the first fix", dest, mph ? "mph" : "km/h");
}

// Connect to the service bus. The first failure is an error, retries are
// logged at debug level.
bool bus_up()
{
    static bool failed_before = false;
    if (g_conn != nullptr) return true;
    void *c = JCIDBUS_conn_create(reinterpret_cast<void *>(&dbus_error_cb), 0);
    if (c != nullptr && JCIDBUS_conn_connect(c, "com.jci.aapa.tsr", kJciServiceBus, nullptr) == 0) {
        JCIDBUS_conn_free(c);
        c = nullptr;
    }
    if (c == nullptr) {
        if (!failed_before) LOGE("tsr: service bus connection failed, retrying");
        else LOGD("tsr: service bus connection failed, retrying");
        failed_before = true;
        return false;
    }
    JCIDBUS_worker_start(c);
    g_conn = c;
    LOGD("tsr: service bus connected");
    return true;
}

void bus_down()
{
    JCIDBUS_worker_stop(g_conn);
    JCIDBUS_conn_disconnect(g_conn);
    JCIDBUS_conn_free(g_conn);
    g_conn = nullptr;
}

// Map the border file; a missing or bad file is logged once and retried
// every pass (country unknown until then).
bool borders_open()
{
    static bool ok = false, logged = false;
    if (ok) return true;
    char path[256];
    const char *err = "cannot locate this library's directory";
    if (libpatch_config::find_sibling_file(reinterpret_cast<const void *>(&tsr_nav_start),
                                           kBorderFile, path, sizeof path)) {
        err = country_db_open(path);
    } else {
        snprintf(path, sizeof path, "%s", kBorderFile);
    }
    ok = err == nullptr;
    if (ok) {
        LOGD("tsr: country borders %s", path);
    } else if (!logged) {
        LOGE("tsr: country borders %s: %s, country unknown", path, err);
    }
    logged = !ok;
    return ok;
}

struct State {
    int    country    = 0;
    int    sent       = -2;     // country last sent, -2 = none
    time_t sent_at    = 0;
    bool   nng        = false;
    int    req_fails  = 0;
    int    backoff    = 1;      // passes to wait before the next reconnect
    int    wait       = 0;      // ... of which still to go
};

// One pass: refresh the country, then report nav data as available unless
// the OEM nav engine is running. The position reply arrives on the bus
// worker thread; it gets a second before it is read.
void pass(State *st)
{
    // After a reconnect for refused requests, wait longer each time.
    if (g_conn == nullptr && st->wait > 0) {
        st->wait--;
        return;
    }
    const bool bus = bus_up();
    if (bus) {
        if (tsr_position_request(g_conn)) {
            st->req_fails = 0;
            st->backoff   = 1;
            sleep_sec(1);
        } else if (++st->req_fails >= kRequestFails) {
            LOGD("tsr: position requests refused, reconnecting in %d s", st->backoff * kPassSec);
            bus_down();
            st->req_fails = 0;
            st->wait      = st->backoff;
            st->backoff   = st->backoff * 2 > kMaxBackoff ? kMaxBackoff : st->backoff * 2;
            return;
        }
    }
    // Without a fresh fix, keep the last country. Where the border file has
    // nothing, the country is unknown (0) and the last unit is kept.
    int32_t lon = 0, lat = 0;
    if (borders_open() && tsr_position_read(&lon, &lat)) {
        bool mph = false;
        const int found = country_db_lookup(lon, lat, &mph);
        const int c = found > 0 ? found : 0;
        if (c != st->country) {
            char la[16], lo[16];
            fmt_e5(lat, la, sizeof la);
            fmt_e5(lon, lo, sizeof lo);
            LOGD("tsr: country %d -> %d (%s), lat %s lon %s", st->country, c,
                 found < 0 ? "unit kept" : mph ? "mph" : "km/h", la, lo);
        }
        st->country = c;
        if (found >= 0) g_mph.store(mph, std::memory_order_relaxed);
    }

    const bool nng = nng_running();
    if (nng != st->nng) {
        LOGD("tsr: OEM nav engine %s", nng ? "running, nav signal left to it"
                                           : "not running, reporting nav data available");
        st->nng  = nng;
        st->sent = -2;
    }
    if (nng || !bus || g_conn == nullptr) return;
    const time_t now = now_sec();
    if (st->country == st->sent && now - st->sent_at < kSignalSec) return;

    // The same signal the OEM nav sends once its map card is ready; country
    // 0 = unknown.
    VbsNaviTsrSignal sig;
    memset(&sig, 0, sizeof sig);
    sig.countrycode         = static_cast<uint8_t>(st->country);
    sig.navdataavailable    = 1;
    sig.builduparea         = 0;
    sig.functionalroadclass = kFrcUnknown;
    uint32_t size = sizeof sig;   // passed by pointer, as the OEM caller does
    const int rc = VBS_NAVI_SetTSRNavigationSignal(g_conn, &sig, &size, nullptr, nullptr);
    if (rc != 0 || st->country != st->sent) {
        LOGD("tsr: NAV_DATA_AVAILABLE=1 country=%u sent (rc=%d)",
             static_cast<unsigned>(sig.countrycode), rc);
    }
    st->sent    = rc == 0 ? st->country : -2;
    st->sent_at = now;
}

void *tsr_main(void *)
{
    boot_unit();
    State st;
    for (;;) {
        pass(&st);
        sleep_sec(kPassSec);
    }
    return nullptr;
}

} // namespace

void tsr_nav_start(void)
{
    if (!libpatch_config::aa_speed_limit_enabled() || g_thread != 0) {
        return;
    }
    if (preload_thread_create(&g_thread, tsr_main, nullptr) != 0) {
        LOGC("tsr: pthread_create failed — no country / nav-ready this boot");
        g_thread = 0;
        return;
    }
    LOGD("tsr: thread started (one pass every %d s)", kPassSec);
}

uint8_t tsr_speed_unit(void)
{
    return g_mph.load(std::memory_order_relaxed) ? AA_SPEED_UNIT_MPH : AA_SPEED_UNIT_KMH;
}
