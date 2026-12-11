// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  leia_lnx_module_pin() (leia_sr_unload_linux.h).
 */

#define _GNU_SOURCE // dladdr, Dl_info
#include <dlfcn.h>

#include "leia_sr_unload_linux.h"

bool
leia_lnx_module_pin(const void *addr, const char **why)
{
	Dl_info info = {0};
	if (dladdr(addr, &info) == 0 || info.dli_fname == NULL) {
		if (why != NULL) {
			*why = "dladdr found no module for the address";
		}
		return false;
	}
	void *self = dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
	if (self == NULL) {
		if (why != NULL) {
			const char *err = dlerror();
			*why = err != NULL ? err : "dlopen(RTLD_NOLOAD | RTLD_NODELETE) failed";
		}
		return false;
	}
	/* Deliberately leaked: the reference is the pin. */
	return true;
}
