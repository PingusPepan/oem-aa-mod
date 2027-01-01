// SPDX-License-Identifier: AGPL-3.0-or-later
//
// bt16pair_consent_test — host self-test for blmjciaapa/bt16pair/consent.h:
// how the device manager's answer to the device-settings query maps to the
// pairing bypass's consent state. Returns non-zero on any failed check.

#include "blmjciaapa/bt16pair/consent.h"

#include <cstdio>
#include <cstring>

using namespace bt16pair;

static int g_fail = 0;

static void expect(const char *what, int rc, const uint32_t *s, Consent want)
{
    const Consent got = consent_from_device_settings(rc, s);
    if (got != want) {
        printf("  FAIL: %s: got %s, want %s\n", what, consent_name(got),
               consent_name(want));
        g_fail = 1;
    } else {
        printf("  ok:   %s -> %s\n", what, consent_name(got));
    }
}

// A device-settings record as the OEM reads it back: version word set, the
// given capabilities, the rest zero.
static void record(uint32_t *s, uint32_t version, uint32_t devcaps)
{
    memset(s, 0, 0x118);
    s[kSettingsVersionWord] = version;
    s[1] = 3;                           // device type
    s[kSettingsDevCapsWord] = devcaps;
}

int main()
{
    uint32_t s[0x118 / 4];

    record(s, kSettingsVersion, kDevCapsNew);
    expect("new device (dialog shown)", kDevMgrOk, s, kConsentPending);

    record(s, kSettingsVersion, kDevCapsAa);
    expect("Android Auto allowed", kDevMgrOk, s, kConsentKnown);

    // Disagree on an earlier connection, or the setting switched Off.
    record(s, kSettingsVersion, kDevCapsMediaOnly);
    expect("Android Auto off (0x20)", kDevMgrOk, s, kConsentRefused);

    record(s, kSettingsVersion, 0);
    expect("no capabilities", kDevMgrOk, s, kConsentUnclassified);

    record(s, kSettingsVersion, kDevCapsAa | kDevCapsMediaOnly);
    expect("unexpected combination", kDevMgrOk, s, kConsentUnclassified);

    record(s, kSettingsVersion, kDevCapsAa);
    expect("query failed", 0xff, s, kConsentUnclassified);

    record(s, 0, kDevCapsAa);
    expect("version word cleared", kDevMgrOk, s, kConsentUnclassified);

    expect("no record", kDevMgrOk, nullptr, kConsentUnclassified);

    if (strcmp(consent_name(kConsentUndecided), "undecided") != 0 ||
        strcmp(consent_name(kConsentAgreed), "agreed") != 0 ||
        strcmp(consent_name(kConsentRefused), "refused") != 0) {
        printf("  FAIL: consent names\n");
        g_fail = 1;
    } else {
        printf("  ok:   consent names\n");
    }

    printf(g_fail ? "bt16pair_consent_test: FAILED\n" : "bt16pair_consent_test: passed\n");
    return g_fail;
}
