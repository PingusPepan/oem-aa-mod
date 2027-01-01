// SPDX-License-Identifier: AGPL-3.0-or-later
//
// cert_time_test — ignore_cert_time (aap_service/tls/cert_time.cpp) against a real libcrypto.
// Repeats the calls of aap_service's SslWrapper::init() and verifyPeer() on test certificates.
//
//   cert_time_test CERTS_DIR stock|ignore
//       Host build (run in CI): the module is linked in.
//   cert_time_test_arm CERTS_DIR stock|ignore /path/to/libpatch-aap_service.so
//       ARM build: preloads the shipped shim, which reads the libpatch.conf next to it, and uses
//       the libcrypto.so.1.0.0 of the system. Runs on the CMU or under qemu-arm.
//
// Returns non-zero on a failed assertion.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <unistd.h>

#ifndef TEST_PRELOADED
#  include "aap_service/tls/cert_time.h"
#endif

// Declared here: the ARM build has no matching OpenSSL headers.
extern "C" {
void *X509_STORE_new(void);
void  X509_STORE_free(void *);
int   X509_STORE_add_cert(void *, void *);
int   X509_STORE_set_flags(void *, unsigned long);
void *X509_STORE_CTX_new(void);
void  X509_STORE_CTX_free(void *);
int   X509_STORE_CTX_init(void *, void *, void *, void *);
void  X509_STORE_CTX_set_time(void *, unsigned long, time_t);
int   X509_STORE_CTX_get_error(void *);
int   X509_verify_cert(void *);
void  X509_free(void *);
void *BIO_new_file(const char *, const char *);
int   BIO_free(void *);
void *PEM_read_bio_X509(void *, void **, void *, void *);
#ifdef TEST_PRELOADED
void  OPENSSL_add_all_algorithms_noconf(void);
#endif
}

static int g_fail = 0;
static std::string g_dir;

static void *load(const char *name)
{
    const std::string path = g_dir + "/" + name;
    void *bio = BIO_new_file(path.c_str(), "r");
    void *cert = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
    if (bio) BIO_free(bio);
    if (!cert) { printf("  FAIL: cannot read %s\n", path.c_str()); exit(2); }
    return cert;
}

// Expects X509_verify_cert() to end with `want` (0 = accepted).
static void check(const char *ca_name, const char *peer_name, const char *when, long long at, int want)
{
    void *ca = load(ca_name), *peer = load(peer_name);
    void *store = X509_STORE_new();
    X509_STORE_add_cert(store, ca);
    X509_STORE_set_flags(store, 0);
    void *ctx = X509_STORE_CTX_new();
    X509_STORE_CTX_init(ctx, store, peer, nullptr);
    X509_STORE_CTX_set_time(ctx, 0, static_cast<time_t>(at));
    const int ret = X509_verify_cert(ctx);
    const int err = X509_STORE_CTX_get_error(ctx);
    const bool pass = err == want && (ret == 1) == (want == 0);
    printf("  %s %-24s %s: ret=%d error=%d", pass ? "ok:  " : "FAIL:", peer_name, when, ret, err);
    if (!pass) { printf(" (want error %d)", want); g_fail = 1; }
    printf("\n");
    X509_STORE_CTX_free(ctx);
    X509_STORE_free(store);
    X509_free(peer);
    X509_free(ca);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
#ifdef TEST_PRELOADED
    // The shim is active only in a process whose argv[0] is aap_service.
    if (argc == 4) {
        char self[] = "aap_service";
        char *args[] = {self, argv[1], argv[2], nullptr};
        setenv("LD_PRELOAD", argv[3], 1);
        execv("/proc/self/exe", args);
        perror("execv");
        return 2;
    }
    const char *shim = getenv("LD_PRELOAD");
    if (argc == 3 && !shim) argc = 0;
    OPENSSL_add_all_algorithms_noconf();
#endif
    if (argc != 3 || (strcmp(argv[2], "stock") != 0 && strcmp(argv[2], "ignore") != 0)) {
        fprintf(stderr, "usage: see the top of cert_time_test.cpp\n");
        return 2;
    }
    g_dir = argv[1];
    const bool ignore = strcmp(argv[2], "ignore") == 0;
#ifndef TEST_PRELOADED
    if (ignore) aap_service_tls::init();
#endif

    // The CMU's time_t has 32 bits: a 2049 clock wraps to 1912, which OpenSSL 1.0.1 reports as 13.
    const int err_2049 = sizeof(time_t) == 4 ? 13 : 10;
    struct { const char *name; long long at; int peer_err, ca_err; } const times[] = {
        {"1970", 0,            9, 9},
        {"2006", 1136073600LL, 9, 9},
        {"2020", 1577836800LL, 0, 0},
        {"2037", 2114380800LL, 10, 0},
        {"2049", 2493072000LL, err_2049, err_2049},
    };

    printf("[%s] peer signed by the CA\n", argv[2]);
    for (const auto &t : times)
        check("ca.pem", "peer.pem", t.name, t.at, ignore ? 0 : t.peer_err);

    printf("[%s] everything else is refused at any time\n", argv[2]);
    for (const auto &t : times) {
        // These fail before the validity period is looked at.
        check("ca.pem", "peer_other_ca.pem",      t.name, t.at, 20);  // no issuer
        check("ca.pem", "peer_self_signed.pem",   t.name, t.at, 18);  // self-signed
        // The CA's own validity period comes first, then the signature.
        check("ca.pem", "peer_bad_signature.pem", t.name, t.at,
              ignore || !t.ca_err ? 7 : t.ca_err);
    }
    printf(g_fail ? "FAILED\n" : "PASSED\n");
    return g_fail;
}
