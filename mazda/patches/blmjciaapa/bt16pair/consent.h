// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Whether the user has allowed Android Auto for the connected device, as the
// device manager reports it. Header-only and free of OEM dependencies so the
// mapping can be exercised by a host test (test/bt16pair_consent_test.cpp).

#ifndef LIBPATCH_BLMJCIAAPA_BT16PAIR_CONSENT_H
#define LIBPATCH_BLMJCIAAPA_BT16PAIR_CONSENT_H

#include <cstdint>

namespace bt16pair {

// Device-settings record, as 32-bit words. The OEM sets the version word to 1
// before the query and reads the capabilities only when the query returns 1
// and the version word is still 1.
constexpr unsigned kSettingsVersionWord = 0;
constexpr unsigned kSettingsDevCapsWord = 2;
constexpr uint32_t kSettingsVersion     = 1;
constexpr int      kDevMgrOk            = 1;

// Device capabilities at connection time. When the device is plugged in, the
// USB manager derives them from the Android Auto mode the head unit keeps for
// the device, so they carry the user's stored choice:
//   kDevCapsNew:       never answered. The OEM shows the first-connection
//                      dialog.
//   kDevCapsAa:        Android Auto allowed: Agree, or Settings › Devices ›
//                      Android Auto switched On. The OEM proceeds.
//   kDevCapsMediaOnly: Android Auto not allowed: Disagree, or the setting
//                      switched Off. The OEM shows no dialog and does not
//                      start Android Auto until the setting is switched On.
// When a session ends, the OEM also switches a device that is still present
// to media for the rest of that connection. That does not change the stored
// mode: the next connection reports the stored choice again.
constexpr uint32_t kDevCapsNew       = 1;
constexpr uint32_t kDevCapsMediaOnly = 0x20;
constexpr uint32_t kDevCapsAa        = 0x8000;

enum Consent {
    kConsentUndecided = 0,  // the OEM has not classified the device yet
    kConsentKnown,          // allowed on an earlier connection
    kConsentPending,        // new device: the first-connection dialog is up
    kConsentAgreed,         // new device: the user pressed Agree
    kConsentRefused,        // Disagree, now or on an earlier connection, or
                            // Android Auto switched Off for the device
    kConsentUnclassified,   // the OEM shows no dialog and starts no Bluetooth
                            // connection, so the session is activated without
                            // waiting
};

inline Consent consent_from_device_settings(int rc, const uint32_t *s)
{
    if (rc != kDevMgrOk || !s || s[kSettingsVersionWord] != kSettingsVersion)
        return kConsentUnclassified;
    switch (s[kSettingsDevCapsWord]) {
        case kDevCapsAa:        return kConsentKnown;
        case kDevCapsNew:       return kConsentPending;
        case kDevCapsMediaOnly: return kConsentRefused;
        default:                return kConsentUnclassified;
    }
}

inline const char *consent_name(int c)
{
    switch (c) {
        case kConsentKnown:        return "known";
        case kConsentPending:      return "pending";
        case kConsentAgreed:       return "agreed";
        case kConsentRefused:      return "refused";
        case kConsentUnclassified: return "unclassified";
        default:                   return "undecided";
    }
}

} // namespace bt16pair

#endif // LIBPATCH_BLMJCIAAPA_BT16PAIR_CONSENT_H
