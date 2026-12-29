// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Host self-test for blmjciaapa/tsr/country_db.
//
//   make -C test country_test && test/build/country_test [resources/speed_limit/countries.bin]
// Without an argument the file is looked for from the repo root, then from test/.

#include "tsr/country_db.h"

#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

namespace {

struct Case {
    const char *name;
    double lat, lon;
    int index;      // OEM country-table index; 0 = unit only, -1 = not stored
    bool mph;
};

const Case kCases[] = {
    {"Prague",                 50.0755,  14.4378,  60, false},   // CZE
    {"Brno",                   49.1951,  16.6068,  60, false},
    {"Bratislava",             48.1486,  17.1077, 202, false},   // SVK
    {"Vienna",                 48.2082,  16.3738,  15, false},   // AUT
    {"Berlin",                 52.5200,  13.4050,  83, false},   // DEU
    {"Warsaw",                 52.2297,  21.0122, 177, false},   // POL
    {"Strasbourg (FR, Rhine)", 48.5734,   7.7521,  76, false},   // FRA
    {"Kehl (DE, Rhine)",       48.5770,   7.8250,  83, false},
    {"Gorlitz station (DE)",   51.1474,  14.9727,  83, false},   // 1.5 km from the Neisse
    {"Zgorzelec (PL, Neisse)", 51.1500,  15.0150, 177, false},
    {"Sid (SRB, 3 km to HR)",  45.1270,  19.2260,  -1, false},   // must not snap into HRV
    {"Monaco",                 43.7384,   7.4246, 147, false},
    {"Dubrovnik (coast)",      42.6507,  18.0944,  56, false},   // HRV
    {"Bergen (fjord)",         60.3913,   5.3221, 166, false},   // NOR
    {"Kiel (fjord)",           54.3233,  10.1394,  83, false},
    {"London",                 51.5074,  -0.1278, 235, true},    // GBR
    {"Belfast",                54.5973,  -5.9301, 235, true},
    {"Dublin",                 53.3498,  -6.2603, 107, false},   // IRL
    {"New York",               40.7128, -74.0060, 236, true},    // USA
    {"Key West (small island)",24.5551, -81.7800, 236, true},
    {"Honolulu",               21.3069,-157.8583, 236, true},
    {"San Juan (PRI)",         18.4655, -66.1057,   0, true},    // mph territory
    {"Douglas (IMN)",          54.1523,  -4.4861,   0, true},
    {"St Helier (JEY)",        49.1868,  -2.1069,   0, true},
    {"Nassau (BHS)",           25.0443, -77.3504,   0, true},
    {"George Town (CYM)",      19.2866, -81.3744,   0, true},
    {"Tijuana (MEX)",          32.5149,-117.0382,   0, false},   // km/h, next to the US
    {"San Ysidro (US border)", 32.5560,-117.0510, 236, true},
    {"Mexico City",            19.4326, -99.1332,   0, false},
    {"El Paso downtown",       31.7587,-106.4869, 236, true},    // ~600 m from the Rio Grande
    {"Ciudad Juarez (MEX)",    31.6904,-106.4245,   0, false},
    {"Brownsville downtown",   25.9017, -97.4975, 236, true},
    {"Matamoros (MEX)",        25.8690, -97.5027,   0, false},
    {"Belize City (BLZ)",      17.5046, -88.1962,   0, true},
    {"Chetumal (MEX)",         18.5001, -88.2961,   0, false},
    {"Toronto",                43.6532, -79.3832,  40, false},   // CAN
    {"Tokyo",                  35.6762, 139.6503, 112, false},   // JPN
    {"Sydney",                -33.8688, 151.2093,  14, false},   // AUS
    {"Johannesburg (unsupp.)",-26.2041,  28.0473,  -1, false},
    {"North Atlantic",         45.0,    -30.0,     -1, false},
};

// A damaged copy of the real file must be rejected before anything is
// mapped; returns the failures.
int damaged_files(const char *path)
{
    FILE *f = std::fopen(path, "rb");
    if (!f) return 1;
    std::vector<uint8_t> good;
    for (int ch; (ch = std::fgetc(f)) != EOF;) good.push_back(static_cast<uint8_t>(ch));
    std::fclose(f);
    if (good.size() < 64) return 1;
    uint32_t countries_off, rings_off;
    std::memcpy(&countries_off, &good[12], 4);
    std::memcpy(&rings_off, &good[16], 4);

    struct Damage { const char *what; void (*apply)(std::vector<uint8_t> &, uint32_t, uint32_t); };
    const Damage kDamage[] = {
        {"truncated header", [](std::vector<uint8_t> &b, uint32_t, uint32_t) { b.resize(20); }},
        {"bad magic",        [](std::vector<uint8_t> &b, uint32_t, uint32_t) { b[0] = 'X'; }},
        {"truncated tables", [](std::vector<uint8_t> &b, uint32_t, uint32_t r) { b.resize(r + 10); }},
        {"country box at INT32_MIN", [](std::vector<uint8_t> &b, uint32_t c, uint32_t) {
             const int32_t v = INT32_MIN;
             std::memcpy(&b[c + 8], &v, 4); }},
        {"inverted ring box", [](std::vector<uint8_t> &b, uint32_t, uint32_t r) {
             const int32_t v = 100000;
             std::memcpy(&b[r + 4], &v, 4); }},
    };
    int fail = 0;
    const char *tmp = "country_test_damaged.bin";
    for (const Damage &d : kDamage) {
        std::vector<uint8_t> b = good;
        d.apply(b, countries_off, rings_off);
        FILE *o = std::fopen(tmp, "wb");
        if (!o) return fail + 1;
        std::fwrite(b.data(), 1, b.size(), o);
        std::fclose(o);
        const char *err = country_db_open(tmp);
        std::printf("%s damaged: %-24s -> %s\n", err ? "ok  " : "FAIL", d.what, err ? err : "accepted");
        if (!err) fail++;
    }
    std::remove(tmp);
    return fail;
}

} // namespace

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1]
                     : access("resources/speed_limit/countries.bin", R_OK) == 0
                         ? "resources/speed_limit/countries.bin"
                         : "../resources/speed_limit/countries.bin";
    int fail = damaged_files(path);
    if (fail) {   // a damaged file was mapped: the real one cannot be opened after it
        std::printf("failures: %d\n", fail);
        return 1;
    }
    if (const char *err = country_db_open(path)) {
        std::printf("%s: %s\n", path, err);
        return 2;
    }
    for (const Case &c : kCases) {
        bool mph = false;
        int idx = country_db_lookup(static_cast<int32_t>(c.lon * 1e5), static_cast<int32_t>(c.lat * 1e5), &mph);
        bool ok = idx == c.index && mph == c.mph;
        std::printf("%s %-24s -> %4d %s (want %d)\n", ok ? "ok  " : "FAIL", c.name, idx,
                    mph ? "mph" : "km/h", c.index);
        if (!ok) fail++;
    }
    // Cost: same country again (the common case), and a miss that scans everything.
    timespec a, b;
    bool m;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 100; i++) country_db_lookup(1443780 + i, 5007550, &m);
    clock_gettime(CLOCK_MONOTONIC, &b);
    std::printf("same-country lookup %.1f us\n", ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 1e5);
    clock_gettime(CLOCK_MONOTONIC, &a);
    country_db_lookup(-3000000, 4500000, &m);
    clock_gettime(CLOCK_MONOTONIC, &b);
    std::printf("full miss (open sea) %.1f us\n", ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 1e3);
    std::printf("failures: %d\n", fail);
    return fail ? 1 : 0;
}
