// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef LIBPATCH_AAP_SERVICE_TLS_CERT_TIME_H
#define LIBPATCH_AAP_SERVICE_TLS_CERT_TIME_H

namespace aap_service_tls {

// Accept phone certificates outside their validity period (ignore_cert_time).
// Until this is called, the OpenSSL overrides only chain through.
void init();

} // namespace aap_service_tls

#endif // LIBPATCH_AAP_SERVICE_TLS_CERT_TIME_H
