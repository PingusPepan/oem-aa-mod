// SPDX-License-Identifier: AGPL-3.0-or-later
//
// GPS position — see tsr_position.h.

#define LOG_TAG "TSR"
#include "../log.h"
#include "tsr_position.h"
#include "../oem/libjcilds.h"

#include <mutex>

namespace {

std::mutex g_mu;
bool       g_have     = false;
int32_t    g_lon      = 0, g_lat = 0;
uint64_t   g_utc      = 0;      // fix time of g_lon/g_lat
uint64_t   g_read_utc = 0;      // fix time handed out last
bool       g_logged   = false;

// Runs on the bus worker thread.
void on_position(void *, const char *err, int type, uint64_t utc, double lat, double lon,
                 int, double, double, double, double, void *)
{
    if (err != nullptr) {
        LOGW("tsr: GetPosition failed: %s", err);
        return;
    }
    // Fix types 1 (3D), 2 (2D) and 3 (dead reckoning) are all usable.
    if (type < 1 || type > 3 || utc == 0 || !(lat >= -90.0 && lat <= 90.0) ||
        !(lon >= -180.0 && lon <= 180.0) || (lat == 0.0 && lon == 0.0)) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_lat  = static_cast<int32_t>(lat * 100000.0);
    g_lon  = static_cast<int32_t>(lon * 100000.0);
    g_utc  = utc;
    g_have = true;
    if (!g_logged) {
        g_logged = true;
        LOGD("tsr: first GPS fix type %d utc %llu lat %.5f lon %.5f", type,
             static_cast<unsigned long long>(utc), lat, lon);
    }
}

} // namespace

bool tsr_position_request(void *conn)
{
    if (LDS_DATA_GetPosition(conn, &on_position, nullptr) != 0) {
        LOGD("tsr: GetPosition request not queued");
        return false;
    }
    return true;
}

bool tsr_position_read(int32_t *lon_e5, int32_t *lat_e5)
{
    std::lock_guard<std::mutex> lk(g_mu);
    // An unchanged fix time means a stale cache.
    if (!g_have || g_utc == g_read_utc) return false;
    g_read_utc = g_utc;
    *lon_e5 = g_lon;
    *lat_e5 = g_lat;
    return true;
}
