#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""mkcountries.py - generate the country border file read by libpatch-blmjciaapa.

Stored: the countries the traffic-sign camera supports (it ignores any other
nav country), and, as country 0 with their unit, the places that only set the
speed-limit unit: the territories that post limits in mph, and Mexico (km/h,
next to the US, so a US car does not keep mph there).

Input: Natural Earth admin-0 countries GeoJSON (public domain), e.g.
  https://raw.githubusercontent.com/nvkelso/natural-earth-vector/v5.1.2/geojson/ne_10m_admin_0_countries.geojson

  python3 mkcountries.py ne_10m_admin_0_countries.geojson \
      ../../resources/speed_limit/countries.bin

Land borders (vertices shared by two countries) are simplified to ~1 km,
~100 m where the unit changes across them (mph / km/h), coastline to ~10 km; islands under 50 km2 (1 km2 where mph is used) are
dropped (a country keeps its largest part). Points are zigzag-varint deltas in 1e-3 deg; bit 0 of each x
delta marks the edge from that point as coastline.

File layout (little-endian), matching blmjciaapa/tsr/country_db.cpp:
  header   "TSRC", u16 version, u16 ncountries, u32 nrings, u32 offsets of
           the country table, ring table and point data, u32 data size,
           u32 reserved (32 bytes)
  country  u8 oem_index, u8 mph, u16 first_ring, u16 nrings, u16 0,
           i32 minlon, minlat, maxlon, maxlat (24 bytes)
  ring     u16 npoints, u16 0, i32 minlon, minlat, maxlon, maxlat,
           u32 offset into the point data (24 bytes)
"""
import json
import math
import struct
import sys

# The OEM country table, in its order and spelling; the index is what the
# head unit sends as the nav country.
OEM_COUNTRIES = """
INVALID AFG ALA ALB DZA ASM AND AGO AIA ATA ATG ARG ARM ABW AUS AUT AZE BHS BHR BGD BRB BLR BEL BLZ
BEN BMU BTN BOL BES BIH BWA BVT BRA IOT BRN BGR BFA BDI KHM CMR CAN CPV CYM CAF TCD CHL CHN CXR
CCK COL COM COG COD COK CRI CIV HRV CUB CUW CYP CZE DNK DJI DMA DOM ECU EGY SLV GNQ ERI EST ETH
FLK FRO FJI FIN FRA GUF PYF ATF GAB GMB GEO DEU GHA GIB GRC GRL GRD GLP GUM GTM GGY GIN GNB GUY
HTI HMD VAT HND HKG HUN ISL IND IDN IRN IRQ IRL IMN ISR ITA JAM JPN JEY JOR KAZ KEN KIR PRK KOR
KWT KGZ LAO LVA LVN LSO LBR LBY LIE LTU LUX MAC MKD MDG MWI MYS MDV MLI MLT MHL MTQ MRT MUS MYT
MEX FSM MDA MCO MNG MNE MSR MAR MOZ MMR NAM NRU NPL NLD NCL NZL NIC NER NGA NIU NFK MNP NOR OMN
PAK PLW PSE PAN PNG PRY PER PHL PCN POL PRT PRI QAT REU ROU RUS RWA BLM SHN KNA LCA MAF SPM VCT
WSM SMR STP SAU SEN SRB SYC SLE SGP SXM SVK SVN SLM SOM ZAF SGS SSD ESP LKA SDN SUR SJM SWZ SWE
CHE SYR TWN TJK TZA THA TLS TGO TKL TON TTO TUN TUR TKM TCA TUV UGA UKR ARE GBR USA UMI URY UZB
VUT VEN VNM VGB VIR WLF ESH YEM ZMB ZWE
""".split()
assert len(OEM_COUNTRIES) == 250

# Countries the traffic-sign camera supports, as OEM table indices.
CAMERA_COUNTRIES = [15, 16, 21, 22, 35, 56, 59, 60, 61, 70, 75, 76, 83, 86, 101, 102, 107, 109, 110,
                 123, 128, 129, 130, 138, 146, 157, 166, 177, 178, 182, 183, 202, 203, 209, 215,
                 216, 228, 233, 235, 236, 40, 149, 14, 159, 119, 147, 3, 11, 112]

# The camera's speed unit: mph in GB and US, km/h elsewhere.
MPH = {0xEB, 0xEC}

# Not camera countries, stored as country 0 for the unit only (True: mph).
# mph: US territories, Crown dependencies, the Bahamas, the Cayman Islands, the
# Turks and Caicos, the British Virgin Islands and Belize. km/h: Mexico, across
# the US border (Canada is a camera country).
UNIT_ONLY = {"PRI": True, "VIR": True, "GUM": True, "ASM": True, "MNP": True, "IMN": True,
             "JEY": True, "GGY": True, "BHS": True, "CYM": True, "TCA": True, "VGB": True,
             "BLZ": True, "MEX": False}

# Natural Earth codes the OEM table spells differently (Lebanon, Solomon Is.).
OEM_ALIAS = {"LBN": "LVN", "SLB": "SLM"}

TOL_BORDER = 0.01       # Douglas-Peucker tolerance, land borders (~1 km; the
                        # source itself is a few hundred m off on some rivers)
TOL_UNIT_BORDER = 0.001  # ... land borders between an mph and a km/h country (~100 m): the
                        # unit changes there, and towns sit on them (El Paso, Brownsville)
TOL_COAST = 0.1         # ... and coastline
MIN_AREA_KM2 = 50       # drop smaller islands
MIN_AREA_MPH_KM2 = 1    # ... where mph is used (keeps e.g. the Florida Keys)
SCALE = 1000            # stored unit = 1e-3 deg
FILE_VERSION = 1


def dp(points, tol):
    """Iterative Douglas-Peucker on a closed ring (list of (x, y))."""
    n = len(points)
    if n < 5:
        return points
    keep = [False] * n
    keep[0] = keep[n - 1] = True
    stack = [(0, n - 1)]
    tol2 = tol * tol
    while stack:
        a, b = stack.pop()
        ax, ay = points[a]
        bx, by = points[b]
        dx, dy = bx - ax, by - ay
        den = dx * dx + dy * dy
        best, bi = -1.0, -1
        for i in range(a + 1, b):
            px, py = points[i]
            if den == 0:
                d = (px - ax) ** 2 + (py - ay) ** 2
            else:
                t = ((px - ax) * dx + (py - ay) * dy) / den
                t = 0.0 if t < 0 else 1.0 if t > 1 else t
                d = (px - ax - t * dx) ** 2 + (py - ay - t * dy) ** 2
            if d > best:
                best, bi = d, i
        if bi >= 0 and best > tol2:
            keep[bi] = True
            stack.append((a, bi))
            stack.append((bi, b))
    out = [p for p, k in zip(points, keep) if k]
    return out if len(out) >= 4 else points


def rings_of(geom):
    if geom["type"] == "Polygon":
        return list(geom["coordinates"])
    if geom["type"] == "MultiPolygon":
        return [r for poly in geom["coordinates"] for r in poly]
    return []


def area_km2(r):
    a = 0.0
    for (x1, y1), (x2, y2) in zip(r, r[1:]):
        a += x1 * y2 - x2 * y1
    lat = sum(y for _, y in r) / len(r)
    return abs(a) / 2 * 111.32 ** 2 * math.cos(math.radians(lat))


def simplify(ring, shared, unit_border):
    """Simplify a closed ring: runs of shared (land-border) vertices at
    TOL_BORDER (TOL_UNIT_BORDER where the unit changes), coast runs at
    TOL_COAST; run endpoints are kept. Returns [(x, y, coast)] where coast
    tells whether the edge FROM the point is coastline (both ends not shared)."""
    pts = ring[:-1] if ring[0] == ring[-1] else ring[:]
    n = len(pts)
    # 0 coast, 1 land border, 2 land border where the unit changes
    flag = [2 if p in unit_border else 1 if p in shared else 0 for p in pts]
    tol = {0: TOL_COAST, 1: TOL_BORDER, 2: TOL_UNIT_BORDER}
    if all(f == flag[0] for f in flag):
        out = dp(pts + [pts[0]], tol[flag[0]])[:-1]
        return [(x, y, flag[0] == 0) for x, y in out]
    # rotate so the ring starts at a run boundary
    start = next(i for i in range(n) if flag[i] != flag[i - 1])
    pts = pts[start:] + pts[:start]
    flag = flag[start:] + flag[:start]
    out = []
    i = 0
    while i < n:
        j = i
        while j + 1 < n and flag[j + 1] == flag[i]:
            j += 1
        # run i..j plus the next vertex (the transition) as its end point
        seg = pts[i:j + 2] if j + 1 < n else pts[i:] + [pts[0]]
        simp = dp(seg, tol[flag[i]]) if len(seg) > 2 else seg
        coast = flag[i] == 0
        out += [(x, y, coast) for x, y in simp[:-1]]
        i = j + 1
    return out


def varint(v):
    z = (v << 1) ^ (v >> 63)          # zigzag
    out = bytearray()
    while True:
        b = z & 0x7F
        z >>= 7
        if z:
            out.append(b | 0x80)
        else:
            out.append(b)
            return out


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    feats = json.load(open(sys.argv[1], encoding="utf-8"))["features"]
    index = {c: i for i, c in enumerate(OEM_COUNTRIES)}
    wanted = set(CAMERA_COUNTRIES)

    # Vertices used by two or more countries = land border.
    owners = {}
    for k, f in enumerate(feats):
        for r in rings_of(f["geometry"]):
            for x, y in r:
                owners.setdefault((x, y), set()).add(k)
    shared = {v for v, o in owners.items() if len(o) > 1}

    # The unit each stored feature sets (None: not stored), for the borders
    # where it changes.
    def unit_of(f):
        p = f["properties"]
        code = p.get("ISO_A3")
        if not code or code == "-99":
            code = p.get("ADM0_A3")
        oem = index.get(OEM_ALIAS.get(code, code), 0)
        if oem in wanted:
            return oem in MPH
        return UNIT_ONLY.get(code)
    units = [unit_of(f) for f in feats]
    unit_border = {v for v in shared
                   if len({units[k] for k in owners[v] if units[k] is not None}) > 1}

    countries, rings, data = [], [], bytearray()
    unit_found = set()
    for f in feats:
        p = f["properties"]
        code = p.get("ISO_A3")
        if not code or code == "-99":
            code = p.get("ADM0_A3")
        oem = index.get(OEM_ALIAS.get(code, code), 0)
        if oem in wanted:
            mph = oem in MPH
        elif code in UNIT_ONLY:
            oem, mph = 0, UNIT_ONLY[code]
        else:
            continue
        min_area = MIN_AREA_MPH_KM2 if mph else MIN_AREA_KM2
        first = len(rings)
        all_rings = rings_of(f["geometry"])
        largest = max(all_rings, key=area_km2) if all_rings else None
        for r in all_rings:
            if area_km2(r) < min_area and r is not largest:    # keep tiny states (MC)
                continue
            q = [(int(round(x * SCALE)), int(round(y * SCALE)), c)
                 for x, y, c in simplify([tuple(v) for v in r], shared, unit_border)]
            off = len(data)
            px = py = 0
            for x, y, c in q:
                data += varint(((x - px) << 1) | (1 if c else 0)) + varint(y - py)
                px, py = x, y
            xs = [x for x, _, _ in q]
            ys = [y for _, y, _ in q]
            rings.append((len(q), min(xs), min(ys), max(xs), max(ys), off))
        if len(rings) == first:
            continue
        rs = rings[first:]
        countries.append((oem, 1 if mph else 0, first, len(rs),
                          min(r[1] for r in rs), min(r[2] for r in rs),
                          max(r[3] for r in rs), max(r[4] for r in rs)))
        if oem == 0:
            unit_found.add(code)
    missing = wanted - {c[0] for c in countries}
    if missing:
        print("ERROR: supported countries without borders:", sorted(OEM_COUNTRIES[m] for m in missing))
        return 1
    missing = set(UNIT_ONLY) - unit_found
    if missing:
        print("ERROR: unit-only places without borders:", sorted(missing))
        return 1

    assert max(r[0] for r in rings) < 65536 and len(rings) < 65536
    countries_off = 32
    rings_off = countries_off + 24 * len(countries)
    data_off = rings_off + 24 * len(rings)
    out = bytearray(struct.pack("<4sHHIIIIII", b"TSRC", FILE_VERSION, len(countries), len(rings),
                                countries_off, rings_off, data_off, len(data), 0))
    for oem, mph, first, n, x0, y0, x1, y1 in countries:
        out += struct.pack("<BBHHHiiii", oem, mph, first, n, 0, x0, y0, x1, y1)
    for npts, x0, y0, x1, y1, off in rings:
        out += struct.pack("<HHiiiiI", npts, 0, x0, y0, x1, y1, off)
    out += data
    with open(sys.argv[2], "wb") as o:
        o.write(out)
    print("%d countries, %d rings, %d points, %d bytes -> %s"
          % (len(countries), len(rings), sum(r[0] for r in rings), len(out), sys.argv[2]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
