// Copyright 2027, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The nominal viewing distance, see leia_viewing_distance.h.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE // mkstemp, fdopen
#endif

#include "leia_viewing_distance.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

bool
leia_vd_valid(float mm)
{
	return isfinite(mm) && mm >= LEIA_VD_MIN_MM && mm <= LEIA_VD_MAX_MM;
}

float
leia_vd_from_sdk(float explicit_mm, float calculated_mm)
{
	if (leia_vd_valid(explicit_mm)) {
		return explicit_mm;
	}
	return leia_vd_valid(calculated_mm) ? calculated_mm : 0.0f;
}

float
leia_vd_choose(float override_mm, float stored_mm)
{
	if (leia_vd_valid(override_mm)) {
		return override_mm;
	}
	return leia_vd_valid(stored_mm) ? stored_mm : LEIA_VD_FALLBACK_MM;
}

// Whole tenths of a millimetre: no decimal point, so no locale.
static long
to_tenths(float mm)
{
	return lroundf(mm * 10.0f);
}

float
leia_vd_load(const char *path)
{
	if (path == NULL || path[0] == '\0') {
		return 0.0f;
	}
	FILE *f = fopen(path, "r");
	if (f == NULL) {
		return 0.0f;
	}
	long tenths = 0;
	char end = '\0';
	const int n = fscanf(f, "v1 %7ld%c", &tenths, &end);
	fclose(f);
	if (n != 2 || end != '\n') {
		return 0.0f;
	}
	const float mm = (float)tenths / 10.0f;
	return leia_vd_valid(mm) ? mm : 0.0f;
}

bool
leia_vd_store(const char *path, float mm)
{
	if (path == NULL || path[0] == '\0' || !leia_vd_valid(mm)) {
		return false;
	}
	const float have = leia_vd_load(path);
	if (have > 0.0f && to_tenths(have) == to_tenths(mm)) {
		return true;
	}
	// A name of its own for each writer: every display processor has a worker
	// that stores, and a shared name could publish a record another one has
	// just truncated.
	char tmp[1024];
	const int len = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
	if (len < 0 || (size_t)len >= sizeof(tmp)) {
		return false;
	}
	const int fd = mkstemp(tmp);
	if (fd < 0) {
		return false;
	}
	FILE *f = fdopen(fd, "w");
	if (f == NULL) {
		(void)close(fd);
		(void)remove(tmp);
		return false;
	}
	const bool wrote = fprintf(f, "v1 %ld\n", to_tenths(mm)) > 0;
	const bool closed = fclose(f) == 0;
	if (!wrote || !closed || rename(tmp, path) != 0) {
		(void)remove(tmp);
		return false;
	}
	return true;
}
