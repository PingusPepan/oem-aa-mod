// SPDX-License-Identifier: AGPL-3.0-or-later
//
// link_tolerance.cpp — keep a wireless Android Auto session through a short
// Wi-Fi dropout.
//
// Stock aap_service ends the session when the phone is silent for 3 to 5 s.
// Two independent timers do that:
//
// 1. Ping, 3000 ms. CoreController::run (0x361bc) pings the phone every 700 ms
//    and ends the session (reason 0x10f = 271) once timeout / 700 + 1 pings are
//    unanswered: 5 pings, ~3.5 s (log line CC_IFACE 1784).
//    CoreController::ping_resp_from_md (0x36998) ends it too when an answer is
//    older than the timeout (CC_IFACE 1818). Both read the same field, set once
//    per session by ControllerCallbacks::serviceDiscoveryRequestCallback, so
//    changing the value stored there covers both: 10000 ms gives 15 pings,
//    ~10.5 s.
//
// 2. Wi-Fi receive, 5000 ms. WiFiAccessory::prepare_device (0x32608) sets it as
//    SO_RCVTIMEO on the session socket; a read that times out ends the session
//    (reason 0x118). 14000 ms keeps it behind the ping check.
//
// Each value is loaded by one `ldr rN,[pc,#imm]`, replaced by a `movw`. The
// literals have no other reader and are left alone. Before a site is written,
// the eight words around it and its literal must match; otherwise it keeps the
// stock value. The sites are handled separately.
//
// The cost: a phone that is really gone is noticed ~7 s later. The ping timer
// is shared with USB sessions, so they get the longer ping timeout as well. An
// unplugged cable is reported by USB itself, not by this timer.
//
// The patch sites and values come from junoh-moon/mazda-cmu-tune
// (waa/aacfix/ping.c, MIT, Copyright (c) 2026 Junoh Moon); see NOTICE.md.

#define LOG_TAG "LINKTOL"
#include "../log.h"
#include "link_tolerance.h"

#include <cstddef>
#include <cstdint>
#include <sys/mman.h>
#include <unistd.h>

namespace {

constexpr unsigned kFpWords = 8;

struct Site {
    const char *name;
    uintptr_t   fp_addr;        // address of fp[0]
    unsigned    patch_index;    // which fp word is replaced
    uint32_t    fp[kFpWords];   // stock words
    uintptr_t   literal_addr;
    uint32_t    stock_ms;       // stock literal
    uint32_t    new_ms;
    uint32_t    new_insn;
};

// ARM A1 encoding of `movw rd, #imm16`.
constexpr uint32_t movw(unsigned rd, uint32_t imm16)
{
    return 0xe3000000u | ((imm16 & 0xf000u) << 4) | (rd << 12) | (imm16 & 0x0fffu);
}

constexpr uint32_t kPingMs = 10000;
constexpr uint32_t kRecvMs = 14000;

constexpr Site kPing = {
    "ping timeout", 0x0003c6a4, 4,
    { 0xe5945008,     // ldr  r5,[r4,#8]     (CoreController)
      0xe5d532bc,     // ldrb r3,[r5,#700]
      0xe3530000,     // cmp  r3,#0
      0x1a00000a,     // bne  0x3c6e0
      0xe59f212c,     // ldr  r2,[pc,#300]   <- 0x3c6b4
      0xe3a03000,     // mov  r3,#0
      0xe58521f8,     // str  r2,[r5,#504]   (timeout, low word)
      0xe58531fc },   // str  r3,[r5,#508]   (timeout, high word)
    0x0003c7e8, 3000, kPingMs, movw(2, kPingMs),
};

constexpr Site kRecv = {
    "Wi-Fi receive timeout", 0x00032608, 3,
    { 0xe52de004,     // push {lr}
      0xe5900064,     // ldr  r0,[r0,#100]   (session socket)
      0xe24dd00c,     // sub  sp,sp,#12
      0xe59f1044,     // ldr  r1,[pc,#68]    <- 0x32614
      0xeb00ab31,     // bl   ales_osal_socket_set_receive_timeout
      0xe3500000,     // cmp  r0,#0
      0x03a00c05,     // moveq r0,#1280
      0x1a000002 },   // bne  0x32634
    0x00032660, 5000, kRecvMs, movw(1, kRecvMs),
};

bool set_prot(uintptr_t addr, size_t len, int prot)
{
    const uintptr_t ps   = (uintptr_t)sysconf(_SC_PAGESIZE);
    const uintptr_t page = addr & ~(ps - 1);
    return mprotect(reinterpret_cast<void *>(page), (addr + len) - page, prot) == 0;
}

bool patch_site(const Site &s)
{
    volatile uint32_t *code = reinterpret_cast<volatile uint32_t *>(s.fp_addr);
    for (unsigned i = 0; i < kFpWords; ++i) {
        const uint32_t found = code[i];
        if (found != s.fp[i]) {
            LOGE("%s: 0x%08x at 0x%05x, expected 0x%08x; unsupported aap_service, "
                 "keeping the stock value", s.name, (unsigned)found,
                 (unsigned)(s.fp_addr + i * 4), (unsigned)s.fp[i]);
            return false;
        }
    }
    const uint32_t literal = *reinterpret_cast<volatile uint32_t *>(s.literal_addr);
    if (literal != s.stock_ms) {
        LOGE("%s: stock value is %u ms, expected %u ms; keeping it",
             s.name, (unsigned)literal, (unsigned)s.stock_ms);
        return false;
    }

    const uintptr_t at = s.fp_addr + s.patch_index * 4;
    if (!set_prot(at, 4, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        LOGE("%s: mprotect failed, keeping the stock %u ms", s.name, (unsigned)s.stock_ms);
        return false;
    }
    code[s.patch_index] = s.new_insn;
    __builtin___clear_cache(reinterpret_cast<char *>(at), reinterpret_cast<char *>(at + 4));
    set_prot(at, 4, PROT_READ | PROT_EXEC);
    LOGE("%s: %u -> %u ms", s.name, (unsigned)s.stock_ms, (unsigned)s.new_ms);
    return true;
}

} // namespace

namespace aap_service_net {

void link_tolerance_init()
{
    patch_site(kPing);
    patch_site(kRecv);
}

} // namespace aap_service_net
