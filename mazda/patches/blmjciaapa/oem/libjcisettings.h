// OEM settings-registry binding (libjcisettings), same self-resolving-thunk
// scheme as libjcilds.h.

#ifndef LIBPATCH_BLMJCIAAPA_LIBJCISETTINGS_H
#define LIBPATCH_BLMJCIAAPA_LIBJCISETTINGS_H

#include <stdint.h>

// Registry trees, as numbered in /jci/settings/Configuration.xml.
enum : int {
	kRegistryRoot   = 1,   // com/jci/maz/cmu/...
	kRegistrySystem = 2,   // com/jci/blm/settings/...
};

// The process-wide registry handle: 0, or an error code. Not closed.
int SETTINGS_Registry_openDefault(void **reg);

// Reads a signed 16-bit value: 0, or an error code (7 = no such key).
int SETTINGS_Registry_getS16(void *reg, int tree, const char *key, int16_t *out);

#endif  // LIBPATCH_BLMJCIAAPA_LIBJCISETTINGS_H
