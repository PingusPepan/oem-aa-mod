// SPDX-License-Identifier: AGPL-3.0-or-later
//
// cert_time.cpp — ignore the validity period of the phone's certificate.
//
// SslWrapper::verifyPeer() checks the phone's certificate against
// /etc/androidauto/ca.pem at the time jciAAPA takes from the car's clock. When
// that clock is wrong (RTC reset after a battery disconnect, GPS jamming or
// spoofing), a good certificate is "not yet valid" or "expired" and the session
// is refused.
//
// SslWrapper::init() builds its X509_STORE and then calls
// X509_STORE_set_flags(store, 0), its only use of that function, so that call is
// where the store gets a verify callback. X509_STORE_CTX_init() copies it into
// the context that X509_verify_cert() uses. aap_service sets no callback itself.
//
// The callback accepts the two validity-period errors and nothing else: the
// signature, the chain to the CA and every other check keep their result.
//
// A clock past January 2038 is negative in the CMU's 32-bit time_t, that is, before
// 1970. Before 1950 OpenSSL 1.0.1 reports a malformed date field (13) instead of
// "not yet valid", so X509_STORE_CTX_set_time() passes 1970 for a negative time.
//
// X509_V_FLAG_NO_CHECK_TIME is not an option here. The CMU ships OpenSSL 1.0.1u,
// which silently ignores it.

#ifndef _GNU_SOURCE
#  define _GNU_SOURCE          // RTLD_NEXT
#endif

#define LOG_TAG "TLS"
#include "../log.h"
#include "cert_time.h"
#include "common/preload.h"

#include <dlfcn.h>
#include <pthread.h>
#include <time.h>

// Opaque here, so the build needs neither OpenSSL headers nor -lcrypto.
struct x509_store_st;
struct x509_store_ctx_st;

namespace {

// Values from <openssl/x509_vfy.h>.
constexpr int kOk              = 0;   // X509_V_OK
constexpr int kCertNotYetValid = 9;   // X509_V_ERR_CERT_NOT_YET_VALID
constexpr int kCertHasExpired  = 10;  // X509_V_ERR_CERT_HAS_EXPIRED

typedef int  (*verify_cb_fn)(int, x509_store_ctx_st *);
typedef int  (*set_flags_fn)(x509_store_st *, unsigned long);
typedef void (*set_time_fn)(x509_store_ctx_st *, unsigned long, time_t);
typedef void (*set_verify_cb_fn)(x509_store_st *, verify_cb_fn);
typedef int  (*get_error_fn)(x509_store_ctx_st *);
typedef void (*set_error_fn)(x509_store_ctx_st *, int);

set_flags_fn     g_real_set_flags = nullptr;
set_time_fn      g_real_set_time = nullptr;
set_verify_cb_fn g_set_verify_cb = nullptr;
get_error_fn     g_get_error = nullptr;
set_error_fn     g_set_error = nullptr;
pthread_once_t   g_resolve_once = PTHREAD_ONCE_INIT;
bool             g_enabled = false;   // written once, before main()

void resolve_functions()
{
    g_real_set_flags = reinterpret_cast<set_flags_fn>(
        dlsym(RTLD_NEXT, "X509_STORE_set_flags"));
    g_real_set_time = reinterpret_cast<set_time_fn>(
        dlsym(RTLD_NEXT, "X509_STORE_CTX_set_time"));
    g_set_verify_cb = reinterpret_cast<set_verify_cb_fn>(
        dlsym(RTLD_NEXT, "X509_STORE_set_verify_cb"));
    g_get_error = reinterpret_cast<get_error_fn>(
        dlsym(RTLD_NEXT, "X509_STORE_CTX_get_error"));
    g_set_error = reinterpret_cast<set_error_fn>(
        dlsym(RTLD_NEXT, "X509_STORE_CTX_set_error"));
}

int ignore_time_cb(int ok, x509_store_ctx_st *ctx)
{
    if (ok)
        return ok;
    const int err = g_get_error(ctx);
    if (err != kCertNotYetValid && err != kCertHasExpired)
        return ok;
    LOGD("certificate validity period ignored (error %d)", err);
    g_set_error(ctx, kOk);
    return 1;
}

} // namespace

namespace aap_service_tls {

void init()
{
    pthread_once(&g_resolve_once, resolve_functions);
    if (!g_set_verify_cb || !g_get_error || !g_set_error) {
        LOGE("ignore_cert_time: libcrypto symbols missing; staying stock");
        return;
    }
    g_enabled = true;
    LOGD("ignore_cert_time=true -> certificate validity period not checked");
}

} // namespace aap_service_tls

// ---- interposers -----------------------------------------------------------

extern "C" PRELOAD_EXPORT
int X509_STORE_set_flags(x509_store_st *store, unsigned long flags)
{
    pthread_once(&g_resolve_once, resolve_functions);
    if (!g_real_set_flags) {
        LOGE("X509_STORE_set_flags: real impl unresolved — cannot chain");
        return 0;
    }
    const int ret = g_real_set_flags(store, flags);
    if (g_enabled)
        g_set_verify_cb(store, ignore_time_cb);
    return ret;
}

extern "C" PRELOAD_EXPORT
void X509_STORE_CTX_set_time(x509_store_ctx_st *ctx, unsigned long flags, time_t t)
{
    pthread_once(&g_resolve_once, resolve_functions);
    if (!g_real_set_time) {
        LOGE("X509_STORE_CTX_set_time: real impl unresolved — cannot chain");
        return;
    }
    g_real_set_time(ctx, flags, g_enabled && t < 0 ? 0 : t);
}
