// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Country lookup over the mapped border file — see country_db.h.

#include "country_db.h"

#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// File layout (little-endian, as written by mkcountries.py): header, the
// country and ring tables, then the ring points as zigzag-varint deltas in
// 1e-3 deg, the x delta shifted left by one with bit 0 = the edge from this
// point is coastline.
struct FileHeader {
    char     magic[4];         // "TSRC"
    uint16_t version;
    uint16_t ncountries;
    uint32_t nrings;
    uint32_t countries_off;
    uint32_t rings_off;
    uint32_t data_off;
    uint32_t data_size;
    uint32_t reserved;
};
static_assert(sizeof(FileHeader) == 32, "on-file layout");

struct Country {
    uint8_t  oem_index, mph;
    uint16_t first_ring, nrings, pad;
    int32_t  minlon, minlat, maxlon, maxlat;
};
static_assert(sizeof(Country) == 24, "on-file layout");

struct Ring {
    uint16_t npoints, pad;
    int32_t  minlon, minlat, maxlon, maxlat;
    uint32_t offset;           // into the point data
};
static_assert(sizeof(Ring) == 24, "on-file layout");

const uint16_t kVersion = 1;

const Country *g_countries = nullptr;
const Ring    *g_rings     = nullptr;
const uint8_t *g_data      = nullptr;
const uint8_t *g_data_end  = nullptr;
int            g_ncountries = 0;

// Coast snap radius in 1e-3 deg (~12 km); longitude is scaled by cos(lat).
const double kSnapDeg = 110.0;

int g_last = -1;   // country slot of the last hit, tried first

// Streams one ring's points (decoded from the varint deltas). Never reads
// past the point data, whatever the file holds.
struct RingReader {
    const uint8_t *p;
    int32_t x = 0, y = 0;
    bool coast = false;            // edge from the current point is coastline

    explicit RingReader(const Ring &r) : p(g_data + r.offset) {}

    int64_t zigzag()
    {
        uint64_t v = 0;
        for (int shift = 0; p < g_data_end && shift < 64; shift += 7) {
            uint8_t b = *p++;
            v |= static_cast<uint64_t>(b & 0x7F) << shift;
            if (!(b & 0x80)) break;
        }
        return static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1);
    }

    void next()
    {
        int64_t dx = zigzag();
        int64_t dy = zigzag();
        coast = (dx & 1) != 0;
        x = clamp(x + (dx >> 1));
        y = clamp(y + dy);
    }

    // Real points are within +-180 deg; the clamp only bounds a damaged
    // file so the edge arithmetic cannot overflow.
    static int32_t clamp(int64_t v)
    {
        const int64_t kLim = 1 << 20;
        return static_cast<int32_t>(v < -kLim ? -kLim : v > kLim ? kLim : v);
    }
};

bool in_box(int32_t x, int32_t y, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t pad)
{
    return x >= x0 - pad && x <= x1 + pad && y >= y0 - pad && y <= y1 + pad;
}

// Even-odd crossing test against one ring (closed implicitly).
int ring_parity(const Ring &r, int32_t x, int32_t y)
{
    RingReader rd(r);
    rd.next();
    const int64_t fx = rd.x, fy = rd.y;
    int64_t px = fx, py = fy;
    int inside = 0;
    for (int i = 1; i <= r.npoints; i++) {
        int64_t cx, cy;
        if (i < r.npoints) { rd.next(); cx = rd.x; cy = rd.y; }
        else { cx = fx; cy = fy; }
        if ((cy > y) != (py > y)) {
            // x of the edge at height y, compared without division
            int64_t lhs = (x - px) * (cy - py), rhs = (cx - px) * (y - py);
            if ((cy - py) > 0 ? lhs < rhs : lhs > rhs) inside ^= 1;
        }
        px = cx; py = cy;
    }
    return inside;
}

bool in_country(const Country &c, int32_t x, int32_t y)
{
    if (!in_box(x, y, c.minlon, c.minlat, c.maxlon, c.maxlat, 0)) return false;
    int inside = 0;
    for (uint16_t k = 0; k < c.nrings; k++) {
        const Ring &r = g_rings[c.first_ring + k];
        if (in_box(x, y, r.minlon, r.minlat, r.maxlon, r.maxlat, 0))
            inside ^= ring_parity(r, x, y);
    }
    return inside != 0;
}

// Squared distance (1e-3 deg, longitude scaled by kx) from the point to the
// nearest coastline edge of the country, or a huge value.
double coast_dist2(const Country &c, double px0, double py0, double kx)
{
    const int32_t pad = static_cast<int32_t>(kSnapDeg / (kx > 0.05 ? kx : 0.05));
    int32_t x = static_cast<int32_t>(px0), y = static_cast<int32_t>(py0);
    double best = 1e30;
    if (!in_box(x, y, c.minlon, c.minlat, c.maxlon, c.maxlat, pad)) return best;
    for (uint16_t k = 0; k < c.nrings; k++) {
        const Ring &r = g_rings[c.first_ring + k];
        if (!in_box(x, y, r.minlon, r.minlat, r.maxlon, r.maxlat, pad)) continue;
        RingReader rd(r);
        rd.next();
        const double fx = rd.x, fy = rd.y;
        double ax = fx, ay = fy;
        bool coast = rd.coast;
        for (int i = 1; i <= r.npoints; i++) {
            double bx, by;
            bool next_coast = false;
            if (i < r.npoints) { rd.next(); bx = rd.x; by = rd.y; next_coast = rd.coast; }
            else { bx = fx; by = fy; }
            if (coast) {
                double ex = (bx - ax) * kx, ey = by - ay;
                double wx = (px0 - ax) * kx, wy = py0 - ay;
                double len2 = ex * ex + ey * ey;
                double t = len2 > 0 ? (wx * ex + wy * ey) / len2 : 0;
                t = t < 0 ? 0 : t > 1 ? 1 : t;
                double dx = wx - t * ex, dy = wy - t * ey;
                double d2 = dx * dx + dy * dy;
                if (d2 < best) best = d2;
            }
            ax = bx; ay = by;
            coast = next_coast;
        }
    }
    return best;
}

// A bounding box in 1e-3 deg that real borders can have.
bool box_ok(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    const int32_t kLon = 181000, kLat = 91000;
    return x0 <= x1 && y0 <= y1 && x0 >= -kLon && x1 <= kLon && y0 >= -kLat && y1 <= kLat;
}

// Checks the header and tables against the file size; the point data is
// bounds-checked as it is read.
const char *check(const uint8_t *m, size_t size)
{
    FileHeader h;
    memcpy(&h, m, sizeof h);
    if (memcmp(h.magic, "TSRC", 4) != 0) return "not a country border file";
    if (h.version != kVersion) return "unsupported version";
    if (h.ncountries == 0 || h.nrings == 0 || h.nrings > 0xFFFF) return "empty or oversized tables";
    if ((h.countries_off | h.rings_off) % 4 != 0) return "misaligned tables";
    if (h.countries_off < sizeof h ||
        h.countries_off + 24ull * h.ncountries > size ||
        h.rings_off + 24ull * h.nrings > size ||
        static_cast<uint64_t>(h.data_off) + h.data_size > size) {
        return "truncated";
    }
    const Country *c = reinterpret_cast<const Country *>(m + h.countries_off);
    for (int i = 0; i < h.ncountries; i++)
        if (c[i].first_ring + c[i].nrings > h.nrings ||
            !box_ok(c[i].minlon, c[i].minlat, c[i].maxlon, c[i].maxlat))
            return "bad country table";
    const Ring *r = reinterpret_cast<const Ring *>(m + h.rings_off);
    for (uint32_t i = 0; i < h.nrings; i++)
        if (r[i].npoints < 3 || r[i].offset >= h.data_size ||
            !box_ok(r[i].minlon, r[i].minlat, r[i].maxlon, r[i].maxlat))
            return "bad ring table";
    return nullptr;
}

} // namespace

const char *country_db_open(const char *path)
{
    if (g_countries != nullptr) return nullptr;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "cannot open";
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(FileHeader))) {
        close(fd);
        return "too short";
    }
    const size_t size = static_cast<size_t>(st.st_size);
    void *map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return "cannot map";
    const uint8_t *m = static_cast<const uint8_t *>(map);
    if (const char *err = check(m, size)) {
        munmap(map, size);
        return err;
    }
    // Stays mapped for the life of the process.
    FileHeader h;
    memcpy(&h, m, sizeof h);
    g_rings      = reinterpret_cast<const Ring *>(m + h.rings_off);
    g_data       = m + h.data_off;
    g_data_end   = g_data + h.data_size;
    g_ncountries = h.ncountries;
    g_countries  = reinterpret_cast<const Country *>(m + h.countries_off);
    return nullptr;
}

int country_db_lookup(int32_t lon_e5, int32_t lat_e5, bool *mph)
{
    if (g_countries == nullptr) {
        if (mph) *mph = false;
        return -1;
    }
    // Stored unit is 1e-3 deg.
    const int32_t x = lon_e5 / 100, y = lat_e5 / 100;
    int hit = -1;
    if (g_last >= 0 && in_country(g_countries[g_last], x, y)) {
        hit = g_last;
    } else {
        for (int i = 0; i < g_ncountries && hit < 0; i++)
            if (i != g_last && in_country(g_countries[i], x, y)) hit = i;
    }
    if (hit < 0) {
        // Just outside the coarse coastline still counts as that country.
        const double kx = cos(lat_e5 / 1e5 * M_PI / 180.0);
        double best = kSnapDeg * kSnapDeg;
        for (int i = 0; i < g_ncountries; i++) {
            double d2 = coast_dist2(g_countries[i], x, y, kx);
            if (d2 < best) { best = d2; hit = i; }
        }
    }
    if (hit < 0) {
        if (mph) *mph = false;
        return -1;
    }
    g_last = hit;
    if (mph) *mph = g_countries[hit].mph != 0;
    return g_countries[hit].oem_index;
}
