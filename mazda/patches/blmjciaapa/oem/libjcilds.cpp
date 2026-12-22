// Self-resolving thunk for the OEM location client (libjcilds-dbus-data-client).
// See libjcilds.h, and oem_thunk.h for the OEM_THUNK macro.

#define LOG_TAG "LIBJCILDS"
#include "../log.h"

#include "libjcilds.h"
#include "oem_thunk.h"

#include <dlfcn.h>

namespace {

// Already loaded in this process; dlopen only takes a reference.
void *oem_sym(const char *name)
{
	static void *handle = dlopen("libjcilds-dbus-data-client.so",
	                             RTLD_NOW | RTLD_GLOBAL);
	void *sym = dlsym(handle ? handle : RTLD_DEFAULT, name);
	if (sym == nullptr) {
		LOGC("oem: dlsym(%s) failed: %s", name, dlerror());
	}
	return sym;
}

} // namespace

OEM_THUNK(int, LDS_DATA_GetPosition,
          (void *conn, LdsGetPositionCb cb, void *user),
          (conn, cb, user), -1)
