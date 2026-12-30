// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef LIBPATCH_AAP_SERVICE_NET_LINK_TOLERANCE_H
#define LIBPATCH_AAP_SERVICE_NET_LINK_TOLERANCE_H

namespace aap_service_net {

// Raises aap_service's ping and Wi-Fi receive timeouts. Call once, at load.
void link_tolerance_init();

} // namespace aap_service_net

#endif // LIBPATCH_AAP_SERVICE_NET_LINK_TOLERANCE_H
