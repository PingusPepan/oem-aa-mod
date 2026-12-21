// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Current country and TSR nav-ready (aa_speed_limit).
//
// A thread that, from start:
//   * sets the unit until the first GPS fix from the car's market setting:
//     mph for a US or UK car, otherwise km/h;
//   * every 15 s looks up the country at the car's GPS position; it sets the
//     unit of the Android Auto speed limit (mph in GB, the US and the stored
//     mph territories, km/h in the other stored countries and in Mexico;
//     elsewhere the last unit is kept);
//   * while the OEM nav engine is not running, reports nav data as available
//     with that country (on a change, and once a minute), as the OEM nav does
//     once its map card is ready, so the traffic-sign camera uses nav input
//     without the card. While the OEM nav runs, the signal is left to it.
//
// Started from the library constructor; no-op unless aa_speed_limit = true.

#ifndef LIBPATCH_BLMJCIAAPA_TSR_TSR_NAV_H
#define LIBPATCH_BLMJCIAAPA_TSR_TSR_NAV_H

#include <stdint.h>

void tsr_nav_start(void);

// AA_SPEED_UNIT_MPH or _KMH for the current country (km/h until known).
uint8_t tsr_speed_unit(void);

#endif // LIBPATCH_BLMJCIAAPA_TSR_TSR_NAV_H
