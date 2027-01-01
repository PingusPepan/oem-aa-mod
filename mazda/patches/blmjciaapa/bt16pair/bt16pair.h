// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Wireless GAL-1.6 Bluetooth-pairing bypass.
//
// Over a wireless dongle at GAL protocol >= 1.6 the phone deliberately
// skips the in-band BluetoothPairingRequest: a real wireless head unit
// pairs Bluetooth earlier, in the Wi-Fi projection bootstrap, so the
// in-band step is redundant there. The OEM has no such bootstrap for a USB
// dongle and still gates session activation on a successful pairing result.
// So over the dongle the session connects but never activates: no "AA
// connected" notification, no video focus, and the dongle detaches after a
// few seconds.
//
// This module delivers the missing pairing result. When the protocol switch
// is on AND the connected USB device name matches a known dongle (or the
// all-devices config override is enabled), it posts a successful pairing
// result to the OEM's own pairing-result handler, which activates the
// session on the OEM worker thread exactly as a real pairing would.
//
// The result is delivered only once the OEM itself is waiting for it:
//   * the session is connected,
//   * the OEM has started the Bluetooth connection (it does that only after
//     the video sink is up and no dialog is on screen), and
//   * the user has allowed Android Auto for this device: either the device
//     manager reports it as a known device, or the user pressed Agree in the
//     first-connection dialog.
// A device connecting for the first time therefore shows the OEM dialog and
// waits for the answer. Agree stores the device and then activates it;
// Disagree stores the refusal and leaves the session alone, on this and every
// later connection, until Android Auto is switched back on for the device in
// Settings › Devices. Without this the session would be activated under the
// dialog, the answer would never be recorded, and the dialog would return on
// every connection.
//
// When the device manager answers neither "new device", "known device" nor
// "Android Auto off", the OEM shows no dialog and starts no Bluetooth
// connection, so the result is delivered as soon as the session is connected
// (see consent.h).
//
// With wireless=true the bypass is off: aaw_session activates the built-in
// wireless session itself.
//
// The trigger is a transparent wrapper around cb_list slot 3
// (ProjectionStatusCb): it always chains to the OEM callback, and only arms
// the bypass on the AAP_PROJECTION_SETUP event for the dongle case.
//
// Wired connections and stock-protocol configs are unaffected: the wrapper
// passes through and the device-name / protocol gates simply don't match.

#ifndef LIBPATCH_BLMJCIAAPA_BT16PAIR_BT16PAIR_H
#define LIBPATCH_BLMJCIAAPA_BT16PAIR_BT16PAIR_H

// Install the ProjectionStatusCb (cb_list slot 3) wrapper. Call from the
// aap_create_session shim, alongside hud_pre_aap_create_session, BEFORE
// chaining to the real SDK entry point (the SDK memcpy's the table into
// the session handle inside aap_create_session). Safe with cb_list==NULL
// (no-op) and idempotent across aap_create_session retries.
void bt16pair_pre_aap_create_session(void *cb_list);

// A new session is starting: forget the previous device's consent. Call from
// the aap_start_session shim before the real call.
void bt16pair_note_session_start(void);

// The device manager answered the OEM's device-settings query for a real USB
// device. rc and settings are the real call's result and output. Call from
// the eDevMgrGetDeviceSettings shim after the real call.
void bt16pair_note_device_settings(int rc, const void *settings);

#endif // LIBPATCH_BLMJCIAAPA_BT16PAIR_BT16PAIR_H
