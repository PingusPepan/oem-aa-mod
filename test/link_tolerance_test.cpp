// SPDX-License-Identifier: AGPL-3.0-or-later
//
// link_tolerance_test — host self-test for aap_service/net/link_tolerance.cpp.
// Maps memory at the two fixed aap_service addresses, fills in the stock words
// and runs the real patch code on them. Nothing is executed from there.

#include "../mazda/patches/aap_service/net/link_tolerance.cpp"

#include <cstdio>
#include <cstring>

static int g_fail = 0;

#define CHECK(cond, msg) do {                                            \
        if (!(cond)) { printf("  FAIL: %s\n", (msg)); g_fail = 1; }      \
        else         { printf("  ok:   %s\n", (msg)); }                  \
    } while (0)

// Written out here, not taken from the code under test.
static const uintptr_t kPingAt = 0x3c6b4, kPingLit = 0x3c7e8;
static const uintptr_t kRecvAt = 0x32614, kRecvLit = 0x32660;
static const uint32_t kPingStock = 0xe59f212c, kPingNew = 0xe3022710;   // movw r2,#10000
static const uint32_t kRecvStock = 0xe59f1044, kRecvNew = 0xe30316b0;   // movw r1,#14000

static const uintptr_t kBase = 0x30000;
static const size_t    kLen  = 0x10000;

static uint32_t &word(uintptr_t a) { return *reinterpret_cast<uint32_t *>(a); }

static void writable() { mprotect(reinterpret_cast<void *>(kBase), kLen, PROT_READ | PROT_WRITE); }

static void stock()
{
    writable();
    memset(reinterpret_cast<void *>(kBase), 0xa5, kLen);
    static const uint32_t ping[8] = { 0xe5945008, 0xe5d532bc, 0xe3530000, 0x1a00000a,
                                      0xe59f212c, 0xe3a03000, 0xe58521f8, 0xe58531fc };
    static const uint32_t recv[8] = { 0xe52de004, 0xe5900064, 0xe24dd00c, 0xe59f1044,
                                      0xeb00ab31, 0xe3500000, 0x03a00c05, 0x1a000002 };
    memcpy(reinterpret_cast<void *>(0x3c6a4), ping, sizeof ping);
    memcpy(reinterpret_cast<void *>(0x32608), recv, sizeof recv);
    word(kPingLit) = 3000;
    word(kRecvLit) = 5000;
}

// Runs the patch; returns the number of words that changed.
static unsigned run()
{
    static uint32_t before[kLen / 4];
    memcpy(before, reinterpret_cast<void *>(kBase), kLen);
    aap_service_net::link_tolerance_init();
    unsigned n = 0;
    for (size_t i = 0; i < kLen / 4; ++i)
        n += before[i] != word(kBase + i * 4);
    return n;
}

int main()
{
    void *m = mmap(reinterpret_cast<void *>(kBase), kLen, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m != reinterpret_cast<void *>(kBase)) {
        printf("cannot map 0x%lx (vm.mmap_min_addr?)\nRESULT: FAIL\n", (unsigned long)kBase);
        return 1;
    }

    printf("[1] stock aap_service: both sites patched\n");
    stock();
    CHECK(run() == 2, "exactly two words change");
    CHECK(word(kPingAt) == kPingNew, "ping is movw r2,#10000");
    CHECK(word(kRecvAt) == kRecvNew, "receive is movw r1,#14000");
    CHECK(word(kPingLit) == 3000 && word(kRecvLit) == 5000, "literals untouched");
    CHECK(run() == 0, "a second run changes nothing");

    printf("[2] any fingerprint word or literal differs: that site stays stock\n");
    for (int site = 0; site < 2; ++site) {
        const uintptr_t fp = site ? 0x32608 : 0x3c6a4, lit = site ? kRecvLit : kPingLit;
        const uintptr_t other = site ? kPingAt : kRecvAt;
        const uint32_t  other_new = site ? kPingNew : kRecvNew;
        for (unsigned i = 0; i < 9; ++i) {
            const uintptr_t a = i < 8 ? fp + i * 4 : lit;
            stock();
            word(a) ^= 1;
            char msg[96];
            const unsigned n = run();
            snprintf(msg, sizeof msg, "0x%05lx differs: only the %s site is patched",
                     (unsigned long)a, site ? "ping" : "receive");
            CHECK(n == 1 && word(other) == other_new, msg);
        }
    }

    printf("[3] neither matches: nothing is written\n");
    stock();
    word(kPingLit) = 3001;
    word(kRecvLit) = 5001;
    CHECK(run() == 0, "no word changes");
    CHECK(word(kPingAt) == kPingStock && word(kRecvAt) == kRecvStock, "both sites stock");

    printf("\n%s\n", g_fail ? "RESULT: FAIL" : "RESULT: PASS");
    return g_fail;
}
