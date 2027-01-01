/* Link-time stand-in for the CMU's libcrypto.so.1.0.0 (cert_time_test_arm); never deployed. */
#define STUB(name) void name(void) {}
STUB(X509_STORE_new) STUB(X509_STORE_free) STUB(X509_STORE_add_cert) STUB(X509_STORE_set_flags)
STUB(X509_STORE_CTX_new) STUB(X509_STORE_CTX_free) STUB(X509_STORE_CTX_init)
STUB(X509_STORE_CTX_set_time) STUB(X509_STORE_CTX_get_error) STUB(X509_verify_cert) STUB(X509_free)
STUB(BIO_new_file) STUB(BIO_free) STUB(PEM_read_bio_X509) STUB(OPENSSL_add_all_algorithms_noconf)
