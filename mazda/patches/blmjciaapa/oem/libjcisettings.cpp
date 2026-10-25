// Self-resolving thunk for the OEM settings registry (libjcisettings).
// See libjcisettings.h, and oem_thunk.h for the OEM_THUNK macro.

#define LOG_TAG "LIBJCISETTINGS"
#include "../log.h"

#include "libjcisettings.h"
#include "oem_thunk.h"

#include <dlfcn.h>

namespace {

// Already loaded in this process; dlopen only takes a reference.
void *oem_sym(const char *name)
{
	static void *handle = dlopen("libjcisettings.so", RTLD_NOW | RTLD_GLOBAL);
	void *sym = dlsym(handle ? handle : RTLD_DEFAULT, name);
	if (sym == nullptr) {
		LOGC("oem: dlsym(%s) failed: %s", name, dlerror());
	}
	return sym;
}

} // namespace

OEM_THUNK(int, SETTINGS_Registry_openDefault, (void **reg), (reg), -1)

OEM_THUNK(int, SETTINGS_Registry_getS16,
          (void *reg, int tree, const char *key, int16_t *out),
          (reg, tree, key, out), -1)
