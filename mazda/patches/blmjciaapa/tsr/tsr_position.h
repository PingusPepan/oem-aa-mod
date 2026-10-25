// SPDX-License-Identifier: AGPL-3.0-or-later
//
// GPS position from the OEM location service (com.jci.lds.data). Its fix
// stops updating while the OEM nav engine owns the GPS; a fix whose time
// has not moved is treated as stale.

#ifndef LIBPATCH_BLMJCIAAPA_TSR_TSR_POSITION_H
#define LIBPATCH_BLMJCIAAPA_TSR_TSR_POSITION_H

#include <stdint.h>

// Queue a request on `conn` (connected, worker running); the reply is async.
// False if it was not queued.
bool tsr_position_request(void *conn);

// Latest valid fix newer than the previous read, lon/lat in 1e-5 degrees.
// Returns false when there is none.
bool tsr_position_read(int32_t *lon_e5, int32_t *lat_e5);

#endif // LIBPATCH_BLMJCIAAPA_TSR_TSR_POSITION_H
