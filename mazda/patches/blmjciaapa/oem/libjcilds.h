// OEM location-service client binding (libjcilds-dbus-data-client), same
// self-resolving-thunk scheme as libjcivbsnaviclient.h.

#ifndef LIBPATCH_BLMJCIAAPA_LIBJCILDS_H
#define LIBPATCH_BLMJCIAAPA_LIBJCILDS_H

#include <stdint.h>

#include "libjcidbus.h"

// GetPosition reply, on the connection's worker thread. err is non-NULL when
// the call failed. type: 0 = no fix, 1 = 3D, 2 = 2D, 3 = dead reckoning.
typedef void (*LdsGetPositionCb)(void *conn, const char *err, int type, uint64_t utc,
                                 double lat, double lon, int alt_m, double heading,
                                 double speed_kmh, double hacc, double vacc, void *user);

// Queues the request: 0, or -1 on failure. Answered from the cached fix.
int LDS_DATA_GetPosition(void *conn, LdsGetPositionCb cb, void *user);

#endif  // LIBPATCH_BLMJCIAAPA_LIBJCILDS_H
