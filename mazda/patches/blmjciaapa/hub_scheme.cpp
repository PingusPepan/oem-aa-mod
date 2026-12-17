// SPDX-License-Identifier: AGPL-3.0-or-later
//
// libpatch-blmjciaapa.so — USB hub scheme override for head units without
// the AA USB hub.
//
// The head unit shows Android Auto only when usbmgr reports hub scheme 4
// (the AA/CarPlay hub). A unit with another hub (the stock non-AA hub,
// schemes 1 and 2) keeps AA hidden. blmjciaapa learns the scheme two ways:
//   - at start-up it asks usbmgr once, through USBMGR_USBGetHubScheme;
//   - after that answer it subscribes to the com.jci.usbmgr.USBHubScheme
//     signal (USBMGR_USBHubScheme_enable). usbmgr sends the real scheme again
//     whenever the hub is enumerated, e.g. when ignition powers the hub up
//     after an early boot, or after a standby wake.
//
// Both callbacks are wrapped here. When usbmgr reports a hub other than the
// AA hub:
//   - blmjciaapa gets 4, so AA becomes available and stays available, with
//     no race and no flicker;
//   - USBHubScheme(4) is broadcast on the service bus, after usbmgr's own
//     signal, as a best effort for the other listeners (Bluetooth start-up,
//     CarPlay, the HMI, ...). Whether each of them acts on it depends on its
//     own state at that moment.
// Scheme 4 (the AA hub) and scheme 0 (no hub enumerated yet, e.g. the hub is
// still powered down before ignition) pass through untouched, so a unit with
// the AA hub is unaffected. Only the calls made from blmjciaapa.so are
// wrapped. Switched by aa_hub_override in libpatch.conf.
//
// Wired AA still needs the real AA hub; this makes wireless AA usable.

#ifndef _GNU_SOURCE
#  define _GNU_SOURCE          // dladdr()
#endif

#define LOG_TAG "HUBSCHEME"
#include "log.h"
#include "common/config.h"
#include "common/preload.h"   // PRELOAD_EXPORT + resolve_real_symbol
#include "common/thread_util.h"
#include "oem/libdbus.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace {

constexpr int kSchemeNone  = 0;
constexpr int kSchemeAaHub = 4;
constexpr int kResultOk    = 1;

constexpr const char *kServiceBusFallback = "unix:path=/tmp/dbus_service_socket";
constexpr const char *kSignalPath   = "/com/jci/usbmgr";
constexpr const char *kSignalIface  = "com.jci.usbmgr";
constexpr const char *kSignalMember = "USBHubScheme";

typedef void (*pfn_get_hub_scheme_cb)(void *conn, int scheme, int result, void *ud);
typedef int  (*pfn_get_hub_scheme)(void *conn, void *cb, void *ud);
typedef void (*pfn_hub_scheme_signal_cb)(void *conn, int scheme, void *ud);
typedef int  (*pfn_hub_scheme_enable)(void *conn, int enable, void *cb, void *ud);

void *g_usbmgr_handle = nullptr;
// One caller each: blmjciaapa asks once at start-up and subscribes once.
pfn_get_hub_scheme_cb    g_oem_get_cb    = nullptr;
pfn_hub_scheme_signal_cb g_oem_signal_cb = nullptr;

// A hub is enumerated and it is not the AA hub.
bool is_other_hub(int scheme)
{
    return scheme != kSchemeNone && scheme != kSchemeAaHub;
}

// Read once at library load (main.cpp); both hooks run once, so the
// "disabled" line is logged at most twice.
bool override_enabled(const char *hook)
{
    if (libpatch_config::aa_hub_override()) {
        return true;
    }
    LOGD("%s: aa_hub_override disabled by config — passing through", hook);
    return false;
}

void *broadcast_aa_hub_scheme_main(void *)
{
    const char *address = getenv("JCI_SERVICE_BUS");
    if (address == nullptr || address[0] == '\0') {
        address = kServiceBusFallback;
    }

    void *conn = dbus_connection_open_private(address, nullptr);
    if (conn == nullptr) {
        LOGE("could not open the service bus (%s), USBHubScheme(4) not sent", address);
        return nullptr;
    }
    dbus_connection_set_exit_on_disconnect(conn, 0);
    if (dbus_bus_register(conn, nullptr) == 0) {
        LOGE("could not register on the service bus, USBHubScheme(4) not sent");
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return nullptr;
    }

    void *msg = dbus_message_new_signal(kSignalPath, kSignalIface, kSignalMember);
    if (msg == nullptr) {
        LOGE("could not allocate USBHubScheme signal");
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return nullptr;
    }

    int32_t scheme = kSchemeAaHub;
    DBusMessageIter iter;
    dbus_message_iter_init_append(msg, &iter);
    if (dbus_message_iter_append_basic(&iter, DBUS_TYPE_INT32, &scheme) == 0) {
        LOGE("could not marshal USBHubScheme signal");
    } else if (dbus_connection_send(conn, msg, nullptr) == 0) {
        LOGE("could not send USBHubScheme signal");
    } else {
        dbus_connection_flush(conn);
        LOGD("broadcast USBHubScheme(%d) on %s", kSchemeAaHub, address);
    }

    dbus_message_unref(msg);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    return nullptr;
}

// The callbacks run on blmjciaapa's service-bus dispatch thread. Connecting
// and sending block, so the broadcast runs on its own short-lived thread and
// never holds up that dispatch.
void broadcast_aa_hub_scheme()
{
    pthread_t th;
    if (preload_thread_create(&th, broadcast_aa_hub_scheme_main, nullptr) == 0) {
        pthread_detach(th);
    } else {
        LOGE("could not start the USBHubScheme(4) broadcast thread");
    }
}

// Start-up answer to USBMGR_USBGetHubScheme.
void get_hub_scheme_cb(void *conn, int scheme, int result, void *ud)
{
    pfn_get_hub_scheme_cb oem_cb = g_oem_get_cb;
    if (result == kResultOk && is_other_hub(scheme)) {
        LOGE("usbmgr reports hub scheme %d (no AA hub), reporting %d instead",
             scheme, kSchemeAaHub);
        if (oem_cb) {
            oem_cb(conn, kSchemeAaHub, result, ud);
        }
        broadcast_aa_hub_scheme();
        return;
    }
    LOGD("usbmgr reports hub scheme %d (result %d), passing through", scheme, result);
    if (oem_cb) {
        oem_cb(conn, scheme, result, ud);
    }
}

// USBHubScheme signal. Our own broadcast comes back here as 4 and passes
// through, so there is no loop.
void hub_scheme_signal_cb(void *conn, int scheme, void *ud)
{
    pfn_hub_scheme_signal_cb oem_cb = g_oem_signal_cb;
    if (is_other_hub(scheme)) {
        LOGE("usbmgr signals hub scheme %d (no AA hub), reporting %d instead",
             scheme, kSchemeAaHub);
        if (oem_cb) {
            oem_cb(conn, kSchemeAaHub, ud);
        }
        broadcast_aa_hub_scheme();
        return;
    }
    LOGD("usbmgr signals hub scheme %d, passing through", scheme);
    if (oem_cb) {
        oem_cb(conn, scheme, ud);
    }
}

bool called_from_blmjciaapa(void *cb)
{
    Dl_info info;
    return cb != nullptr && dladdr(cb, &info) != 0 && info.dli_fname != nullptr &&
           strstr(info.dli_fname, "blmjciaapa.so") != nullptr;
}

}  // namespace

// Declared here so resolve_real_symbol can exclude them.
extern "C" PRELOAD_EXPORT int USBMGR_USBGetHubScheme(void *conn, void *cb, void *ud);
extern "C" PRELOAD_EXPORT int USBMGR_USBHubScheme_enable(void *conn, int enable, void *cb,
                                                         void *ud);

extern "C" PRELOAD_EXPORT int USBMGR_USBGetHubScheme(void *conn, void *cb, void *ud)
{
    static pfn_get_hub_scheme real = nullptr;
    if (real == nullptr) {
        real = reinterpret_cast<pfn_get_hub_scheme>(resolve_real_symbol(
            "USBMGR_USBGetHubScheme", "libjciusbmgr_client.so",
            "/jci/lib/libjciusbmgr_client.so",
            reinterpret_cast<void *>(&USBMGR_USBGetHubScheme), &g_usbmgr_handle));
        if (real == nullptr) {
            LOGC("USBMGR_USBGetHubScheme: real symbol not found");
            return -1;
        }
    }

    if (!called_from_blmjciaapa(cb) || !override_enabled("USBMGR_USBGetHubScheme")) {
        return real(conn, cb, ud);
    }
    g_oem_get_cb = reinterpret_cast<pfn_get_hub_scheme_cb>(cb);
    return real(conn, reinterpret_cast<void *>(&get_hub_scheme_cb), ud);
}

extern "C" PRELOAD_EXPORT int USBMGR_USBHubScheme_enable(void *conn, int enable, void *cb,
                                                         void *ud)
{
    static pfn_hub_scheme_enable real = nullptr;
    if (real == nullptr) {
        real = reinterpret_cast<pfn_hub_scheme_enable>(resolve_real_symbol(
            "USBMGR_USBHubScheme_enable", "libjciusbmgr_client.so",
            "/jci/lib/libjciusbmgr_client.so",
            reinterpret_cast<void *>(&USBMGR_USBHubScheme_enable), &g_usbmgr_handle));
        if (real == nullptr) {
            LOGC("USBMGR_USBHubScheme_enable: real symbol not found");
            return -1;
        }
    }

    if (!called_from_blmjciaapa(cb) || !override_enabled("USBMGR_USBHubScheme_enable")) {
        return real(conn, enable, cb, ud);
    }
    // Same wrapper for enable and disable, so a disable matches what was
    // registered.
    g_oem_signal_cb = reinterpret_cast<pfn_hub_scheme_signal_cb>(cb);
    return real(conn, enable, reinterpret_cast<void *>(&hub_scheme_signal_cb), ud);
}
