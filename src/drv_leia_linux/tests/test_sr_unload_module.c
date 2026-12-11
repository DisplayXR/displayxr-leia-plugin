// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Test module for test_sr_unload_linux: stands in for the plug-in .so
 *         that pins itself while SR still points into its code.
 */

#include "leia_sr_unload_linux.h"

#include <stdbool.h>

__attribute__((visibility("default"))) bool
test_module_pin_self(void)
{
	const char *why = NULL;
	return leia_lnx_module_pin((const void *)&test_module_pin_self, &why);
}

__attribute__((visibility("default"))) int
test_module_answer(void)
{
	return 42;
}
