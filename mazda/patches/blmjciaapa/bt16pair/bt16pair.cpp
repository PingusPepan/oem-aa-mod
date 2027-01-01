// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Wireless GAL-1.6 Bluetooth-pairing bypass. See bt16pair.h for the
// full rationale.

#define LOG_TAG "BT16PAIR"
#include "../log.h"
#include "bt16pair.h"
#include "consent.h"

#include "common/config.h"        // libpatch_config::use_protocol_v1_6()
#include "common/preload.h"       // PRELOAD_EXPORT, resolve_real_symbol()
#include "../oem/blmjciaapa.h"    // AapConnectionManager_* accessors
#include "../oem/libdbus.h"
#include "common/thread_util.h"

#include <atomic>
#include <pthread.h>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <string>

namespace {

// cb_list slot 3 = RaceAap::ProjectionStatusCb(void* user, int ev,
// void* data). Authoritative layout from RaceAap::Init (blmjciaapa.so
// FW 74.00.324A, file offset 0x8c64c) — a 76-byte / 19-word-slot table:
//   [0] OnErrorCb          [5] BtPairingReqCb    [10] NULL (nav/HUD slot)
//   [1] SessionStatusCb    [6] BtAuthStatusCb    [11..17] NULL
//   [2] StreamRequestCb    [7] NULL              [18] user_ctx
//   [3] ProjectionStatusCb [8] MediaPlaybackStatusCb
//   [4] AudioStateCb       [9] PhoneStatusCb
// Slot 18 is the user context the SDK passes as the 1st arg to every
// callback (OEM leaves it NULL). Re-harvest after any OEM update.
constexpr int kCbListProjSlot = 3;

// AAP_ProjectionEventType values (RaceAap Enum2Str table):
//   0x400 NONE, 0x401 ON, 0x402 OFF, 0x403 SETUP, 0x404 CONFIG.
constexpr int kAapProjectionSetup = 0x403;

// USB device name (AapConnectionManager + 0x54) presented by the
// wireless dongle in passthrough mode. A wired phone reports its own
// model name (e.g. "Pixel 9 Pro XL") instead.
constexpr char const *kDongleDevNames[] = {
    "AAWireless",
    "smartBox",
    "smartlinkBox",
    "carplay",
    "carlink",
    "motorolama1",
    "AutoKit",
    "Accessory",
    "CAR2"
};

// AapConnectionManager session-state values (`state_`, instance + 0xdc).
// Offset EMPIRICALLY pinned by a 3-state /proc/mem object diff
// (idle/wired/dongle, 2026-07-06): IDLE while idle, CONNECTED the moment
// the AOA session connects (the dongle parks here at GAL 1.6 waiting for
// the BT pairing request the phone never sends), ACTIVATED once
// ActivateAapSession runs.
constexpr int kStateConnected = 2;   // CONNECTED (dongle parks here at GAL 1.6)
constexpr int kStateActivated = 3;   // ACTIVATED

// Bluetooth object: u8, 1 once the OEM has started the Bluetooth connection
// for this device, cleared on disconnect. The OEM starts it only when the
// video sink is up and no dialog is on screen, and from then on waits for the
// pairing result.
constexpr unsigned kBtConnStarted = 0x15;

// First-connection dialog answers as the OEM reports them to the device
// registry.
constexpr int kDialogResultAgreed   = 3;
constexpr int kDialogResultRefused  = 4;

constexpr const char *kCdrpSoname = "libjcicdrp_client.so";
constexpr const char *kCdrpPath   = "/jci/lib/libjcicdrp_client.so";

using bt16pair::consent_name;
using bt16pair::kConsentUndecided;
using bt16pair::kConsentKnown;
using bt16pair::kConsentPending;
using bt16pair::kConsentAgreed;
using bt16pair::kConsentRefused;
using bt16pair::kConsentUnclassified;

// Whether the user has allowed Android Auto for the connected device
// (a bt16pair::Consent).
std::atomic<int> g_consent(kConsentUndecided);

// Bumped on every session start, so a waiting activator can tell that the
// session it was armed for is gone.
std::atomic<unsigned> g_session_seq(0);

constexpr const char *kServiceBusFallback =
    "unix:path=/tmp/dbus_service_socket";
constexpr const char *kNotificationPath = "/com/NNG/Api/Server";
constexpr const char *kNotificationIface =
    "com.NNG.Api.Server.NotificationBar";
constexpr const char *kNotificationMember = "ETCNotification";

// Original OEM ProjectionStatusCb, saved when we wrap slot 3. RaceAap::Init
// builds the cb_list once per BLM process, so a single global suffices.
typedef int (*ProjStatusFn)(void *user, int ev, void *data);
ProjStatusFn g_orig_proj_cb = nullptr;

// Single-flight guard for the deferred activator: at most one poll thread
// per session, re-armable within the session once the previous one has
// exited.
pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
bool g_activator_running = false;
unsigned g_activator_seq = 0;      // session the in-flight activator serves

// Match known dongle names as case-insensitive substrings of the current
// device name.
bool is_known_device(const char* currentDeviceName)
{
    if (currentDeviceName == nullptr) return false;

    const size_t elementCount = sizeof(kDongleDevNames) / sizeof(kDongleDevNames[0]);

    for (size_t i = 0; i < elementCount; ++i) {
        if (strcasestr(currentDeviceName, kDongleDevNames[i]) != nullptr) {
            return true;
        }
    }
    return false;
}

void show_detected_device_notification(const char *device_name)
{
    if (device_name == nullptr || device_name[0] == '\0') {
        return;
    }

    const char *address = getenv("JCI_SERVICE_BUS");
    if (address == nullptr || address[0] == '\0') {
        address = kServiceBusFallback;
    }

    void *conn = dbus_connection_open_private(address, nullptr);
    if (conn == nullptr) {
        LOGW("bt16pair: could not open service bus for device notification");
        return;
    }
    dbus_connection_set_exit_on_disconnect(conn, 0);
    if (dbus_bus_register(conn, nullptr) == 0) {
        LOGW("bt16pair: could not register device-notification bus connection");
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return;
    }

    void *msg = dbus_message_new_signal(
        kNotificationPath, kNotificationIface, kNotificationMember);
    if (msg == nullptr) {
        LOGW("bt16pair: could not allocate device-notification signal");
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return;
    }

    char text[160];
    snprintf(text, sizeof(text), "Detected device: '%.142s'", device_name);
    const char *text1 = text;
    const char *text2 = "";
    // Generated callback ABI is int32,string,string,int32 (not bool for beep).
    int32_t notification_type = 0;
    int32_t play_beep = 0;
    DBusMessageIter iter;
    dbus_message_iter_init_append(msg, &iter);
    bool marshalled =
        dbus_message_iter_append_basic(
            &iter, DBUS_TYPE_INT32, &notification_type) != 0 &&
        dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &text1) != 0 &&
        dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &text2) != 0 &&
        dbus_message_iter_append_basic(
            &iter, DBUS_TYPE_INT32, &play_beep) != 0;

    if (!marshalled) {
        LOGW("bt16pair: could not marshal device-notification signal");
    } else if (dbus_connection_send(conn, msg, nullptr) == 0) {
        LOGW("bt16pair: could not send device-notification signal");
    } else {
        dbus_connection_flush(conn);
        LOGD("bt16pair: displayed detected device notification: \"%s\"", text);
    }

    dbus_message_unref(msg);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
}

bool bt_connection_started()
{
    void *aap = Singleton_AapProc_GetInstance();
    void *bt  = aap ? AapProc_GetBluetooth(aap) : nullptr;
    if (!bt) return false;
    return *(static_cast<const volatile unsigned char *>(bt) + kBtConnStarted) == 1;
}

// Deferred activator.
//
// Runs only for the dongle (the caller gates on the device name). On a wired
// phone the OEM receives the in-band Bluetooth pairing request and its
// pairing-result handler activates the session, which is what gives AA the
// video focus. Over a wireless dongle at GAL 1.6 the phone skips that
// request, so the OEM parks at CONNECTED(2) forever.
//
// This thread waits until the OEM is itself waiting for that pairing result,
// then delivers a successful one through the OEM's own handler, so the
// activation runs on the OEM worker thread. Each poll:
//   - a newer session has started, or the session left CONNECTED(2) after
//     reaching it: the session this thread was armed for is gone. Stop.
//   - AA already holds video focus, or state==ACTIVATED(3): a genuine
//     activation happened (a pairing request that did arrive). Stop.
//   - Android Auto is refused for the device: Disagree, now or on an earlier
//     connection, or switched Off in Settings. Stop, as the OEM does.
//   - state==CONNECTED(2), the OEM has started the Bluetooth connection and
//     the device is allowed (known, or the user pressed Agree): deliver the
//     pairing result, once.
//   - state==CONNECTED(2) and the OEM's device-settings query gave neither
//     the new-device nor the known-device answer: the OEM shows no dialog and
//     starts no Bluetooth connection, so deliver the pairing result at once.
//   - otherwise keep waiting.
// The wait for CONNECTED(2) is bounded. The wait after it is not: the
// first-connection dialog stays up until the user answers it, and the thread
// ends with the session. Any other wait longer than ~10 s is logged as a
// warning and the thread keeps waiting.
void *activator_thread(void *arg)
{
    const unsigned   my_seq        = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    const int        kConnectTries = 30;     // ~3 s ceiling to reach CONNECTED(2)
    const useconds_t kStepUs       = 100000; // 100 ms poll interval
    const int        kStallPolls   = 100;    // ~10 s before a stalled wait is logged

    LOGD("bt16pair: activator thread started for session #%u (poll every %d ms)",
         my_seq, static_cast<int>(kStepUs / 1000));

    bool injected       = false;
    bool connected_seen = false;
    int  logged_consent = -1;
    int  logged_bt      = -1;
    int  waited_polls   = 0;
    bool stall_logged   = false;
    for (int i = 0; ; ++i) {
        if (g_session_seq.load() != my_seq) {
            LOGD("bt16pair: a newer session started; activator for #%u stops", my_seq);
            break;
        }

        void *aap = Singleton_AapProc_GetInstance();
        void *vm  = aap ? AapProc_GetVideoManager(aap) : nullptr;
        int   focus = vm ? VideoManager_IsAAVideoInFocus(vm) : 0;
        void *cm  = AapConnectionManager_instance();
        int   state = cm ? AapConnectionManager_session_state(cm) : -1;
        const int  consent    = g_consent.load();
        const bool bt_started = bt_connection_started();

        LOGV("bt16pair: activator poll #%d: focus=%d cm=%p state=%d consent=%s "
             "bt_started=%d", i + 1, focus, cm, state, consent_name(consent),
             bt_started ? 1 : 0);

        // Natural activation already happened — nothing to do.
        if (focus || state == kStateActivated) {
            LOGD("bt16pair: AA activated on its own after ~%d ms "
                 "(focus=%d state=%d); no pairing result needed",
                 i * 100, focus, state);
            break;
        }

        if (cm && state == kStateConnected) {
            connected_seen = true;

            if (consent == kConsentRefused) {
                LOGD("bt16pair: Android Auto is off for this device "
                     "(Disagree or Settings); not activating");
                break;
            }

            if (consent == kConsentUnclassified) {
                LOGD("bt16pair: state==CONNECTED(2), device-settings query "
                     "unclassified after ~%d ms — delivering pairing result",
                     i * 100);
                AAPA_BTPairingResult_svc(nullptr, nullptr, 1);
                injected = true;
                break;
            }

            // The OEM is parked waiting for a pairing result that will never
            // arrive, and the device is allowed. Deliver it.
            if (bt_started &&
                (consent == kConsentKnown || consent == kConsentAgreed)) {
                LOGD("bt16pair: state==CONNECTED(2), BT connection started, "
                     "consent=%s after ~%d ms — delivering pairing result",
                     consent_name(consent), i * 100);
                AAPA_BTPairingResult_svc(nullptr, nullptr, 1);
                injected = true;
                break;
            }

            if (consent != logged_consent || (bt_started ? 1 : 0) != logged_bt) {
                LOGD("bt16pair: waiting (consent=%s bt_started=%d)",
                     consent_name(consent), bt_started ? 1 : 0);
                logged_consent = consent;
                logged_bt      = bt_started ? 1 : 0;
                waited_polls   = 0;
                stall_logged   = false;
            }

            // Only an open dialog is expected to keep the session waiting.
            // Anything else this long means the OEM never reached the point
            // of waiting for the pairing result; keep waiting, but say so.
            if (consent != kConsentPending && !stall_logged &&
                ++waited_polls >= kStallPolls) {
                LOGW("bt16pair: still waiting after ~%d ms (consent=%s "
                     "bt_started=%d); Android Auto not activated yet",
                     kStallPolls * 100, consent_name(consent),
                     bt_started ? 1 : 0);
                stall_logged = true;
            }
        } else if (connected_seen) {
            LOGD("bt16pair: session left CONNECTED(2) (state=%d); not activating",
                 state);
            break;
        } else if (i >= kConnectTries) {
            // The session never reached CONNECTED(2), so there is nothing to
            // activate.
            LOGD("bt16pair: session did not reach CONNECTED(2) within ~%d ms "
                 "(state=%d); not activating", i * 100, state);
            break;
        }

        usleep(kStepUs);
    }

    pthread_mutex_lock(&g_mu);
    if (g_activator_seq == my_seq) g_activator_running = false;
    pthread_mutex_unlock(&g_mu);
    LOGD("bt16pair: activator thread for session #%u exiting (injected=%d)",
         my_seq, injected ? 1 : 0);
    return nullptr;
}

void spawn_activator_once(void)
{
    const unsigned seq = g_session_seq.load();

    // One activator per session. An activator still waiting for an earlier
    // session stops by itself and must not block this one.
    pthread_mutex_lock(&g_mu);
    bool spawn = !(g_activator_running && g_activator_seq == seq);
    if (spawn) {
        g_activator_running = true;
        g_activator_seq     = seq;
    }
    pthread_mutex_unlock(&g_mu);

    if (!spawn) {
        LOGD("bt16pair: activator already in flight for session #%u; "
             "not re-spawning", seq);
        return;
    }

    pthread_t t;
    if (preload_thread_create(&t, activator_thread,
            reinterpret_cast<void *>(static_cast<uintptr_t>(seq))) == 0) {
        pthread_detach(t);
        LOGD("bt16pair: spawned deferred pairing-bypass activator");
    } else {
        LOGW("bt16pair: pthread_create failed; clearing single-flight guard");
        pthread_mutex_lock(&g_mu);
        if (g_activator_seq == seq) g_activator_running = false;
        pthread_mutex_unlock(&g_mu);
    }
}

// Transparent ProjectionStatusCb wrapper. Always chains to the OEM
// callback first (keeps native behaviour intact), then — only for the
// wireless GAL-1.6 case — arms the deferred activator on SETUP.
int our_projection_status_cb(void *user, int ev, void *data)
{
    int rc = g_orig_proj_cb ? g_orig_proj_cb(user, ev, data) : 0;

    // With wireless=true, aaw_session owns session activation. This bypass is
    // for USB wireless-AA dongles; stand down to avoid a second activation.
    if (libpatch_config::wireless_enabled()) {
        return rc;
    }

    // Per-invocation trace (verbose; every projection event reaches here).
    // Resolve the connection manager / device name / session state for both
    // the log and the SETUP gate below.
    void       *cm    = AapConnectionManager_instance();
    const char *dev   = cm ? AapConnectionManager_dev_name(cm) : nullptr;
    int         state = cm ? AapConnectionManager_session_state(cm) : -1;
    bool        all_devices = libpatch_config::bt_pairing_bypass_all_devices();
    LOGV("bt16pair: proj cb: ev=0x%x user=%p data=%p v1_6=%d cm=%p "
            "dev=\"%s\" state=%d all_devices=%d (orig_cb=%p rc=%d)",
         ev, user, data, libpatch_config::use_protocol_v1_6() ? 1 : 0, cm,
            dev ? dev : "(null)", state, all_devices ? 1 : 0,
         reinterpret_cast<void *>(g_orig_proj_cb), rc);

    if (ev != kAapProjectionSetup) {
        LOGV("bt16pair: proj cb: ev 0x%x is not AAP_PROJECTION_SETUP (0x%x); "
             "not arming", ev, kAapProjectionSetup);
        return rc;
    }
    if (!libpatch_config::use_protocol_v1_6()) {
        LOGD("bt16pair: proj cb: SETUP but use_protocol_v1_6 disabled; not arming");
        return rc;
    }
    if (!cm) {
        LOGW("bt16pair: proj cb: SETUP but AapConnectionManager unavailable; "
             "not arming");
        return rc;
    }

    if (libpatch_config::bt_pairing_show_device_notification()) {
        show_detected_device_notification(dev);
    }

    if (!all_devices && (!dev || !is_known_device(dev))) {
        LOGD("bt16pair: proj cb: SETUP but dev=\"%s\" is not known dongle; not arming",
             dev ? dev : "(null)");
        return rc;
    }

    LOGD("bt16pair: AAP_PROJECTION_SETUP on \"%s\" with use_protocol_v1_6 "
        "(state=%d all_devices=%d) — arming BT-pairing bypass",
        dev ? dev : "(null)", state, all_devices ? 1 : 0);

    spawn_activator_once();
    return rc;
}

} // namespace

void bt16pair_pre_aap_create_session(void *cb_list)
{
    if (!cb_list) {
        LOGW("bt16pair_pre_aap_create_session: NULL cb_list, skipping");
        return;
    }

    void **slots = static_cast<void **>(cb_list);

    // Idempotent across aap_create_session retries (the OEM re-passes the
    // same cb_list stack buffer on rc==0x104): never re-save our own
    // wrapper as the "original", or we'd recurse infinitely.
    if (slots[kCbListProjSlot] ==
        reinterpret_cast<void *>(&our_projection_status_cb)) {
        return;
    }

    g_orig_proj_cb =
        reinterpret_cast<ProjStatusFn>(slots[kCbListProjSlot]);
    slots[kCbListProjSlot] =
        reinterpret_cast<void *>(&our_projection_status_cb);

    LOGD("bt16pair_pre_aap_create_session: cb_list=%p slot[%d] %p -> %p "
         "(proj status wrapper)",
         cb_list, kCbListProjSlot, reinterpret_cast<void *>(g_orig_proj_cb),
         reinterpret_cast<void *>(&our_projection_status_cb));
}

void bt16pair_note_session_start(void)
{
    g_consent.store(kConsentUndecided);
    const unsigned seq = g_session_seq.fetch_add(1) + 1;
    LOGD("bt16pair: session #%u starting; consent reset", seq);
}

void bt16pair_note_device_settings(int rc, const void *settings)
{
    const uint32_t *s = static_cast<const uint32_t *>(settings);
    const bt16pair::Consent c = bt16pair::consent_from_device_settings(rc, s);
    g_consent.store(c);
    LOGD("bt16pair: device settings rc=0x%x version=%d devCaps=0x%05x -> consent=%s",
         rc, s ? static_cast<int>(s[bt16pair::kSettingsVersionWord]) : -1,
         s ? static_cast<unsigned>(s[bt16pair::kSettingsDevCapsWord]) : 0u,
         consent_name(c));
}

// The OEM reports the answer to a first-connection dialog to the device
// registry through this call. It is shared with other projection services in
// the same process, so the answer is only taken while the Android Auto dialog
// for the current device is pending. The call itself is always passed on
// unchanged.
extern "C" PRELOAD_EXPORT int CDRP_SetConfirmationDialogResult(
    void *conn, int result, const char *key, unsigned len, void *cb, void *user)
{
    typedef int (*real_fn)(void *, int, const char *, unsigned, void *, void *);
    static real_fn real = nullptr;
    static void *handle = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        real = reinterpret_cast<real_fn>(resolve_real_symbol(
            "CDRP_SetConfirmationDialogResult", kCdrpSoname, kCdrpPath,
            reinterpret_cast<void *>(&CDRP_SetConfirmationDialogResult), &handle));
        if (!real)
            LOGE("real CDRP_SetConfirmationDialogResult unresolved");
    }

    int expected = kConsentPending;
    if (result == kDialogResultAgreed) {
        if (g_consent.compare_exchange_strong(expected, kConsentAgreed))
            LOGD("bt16pair: first-connection dialog: Agree");
    } else if (result == kDialogResultRefused) {
        if (g_consent.compare_exchange_strong(expected, kConsentRefused))
            LOGD("bt16pair: first-connection dialog: Disagree");
    }

    return real ? real(conn, result, key, len, cb, user) : 0;
}
