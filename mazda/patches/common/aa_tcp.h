// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Is the wireless Android Auto TCP connection up? Used by the aaw_listend and
// aaw_handler tools (through tools/aaw.h). Plain libc, so a shim can use it too.

#ifndef LIBPATCH_COMMON_AA_TCP_H
#define LIBPATCH_COMMON_AA_TCP_H

#include <stdio.h>

namespace aa_tcp {

// Is there an ESTABLISHED (01) TCP connection on the AA port? Read from
// /proc/net/tcp; aap_service's listening socket is in LISTEN (0A) and does not
// count.
inline bool established(unsigned port)
{
    FILE *f = fopen("/proc/net/tcp", "r");
    if (!f) return false;
    char line[512];
    bool found = false;
    if (fgets(line, sizeof line, f)) {                 // header row
        while (!found && fgets(line, sizeof line, f)) {
            unsigned lport = 0, st = 0;
            //  sl: local_addr:PORT rem_addr:PORT ST ...
            if (sscanf(line, "%*u: %*8x:%x %*8x:%*x %x", &lport, &st) == 2 &&
                lport == port && st == 1)
                found = true;
        }
    }
    fclose(f);
    return found;
}

} // namespace aa_tcp

#endif // LIBPATCH_COMMON_AA_TCP_H
