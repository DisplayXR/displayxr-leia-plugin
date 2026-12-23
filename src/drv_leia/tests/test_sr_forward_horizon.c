// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for the runtime's forward horizon as the SR weaver gets it
 *         (leia_sr_forward_horizon.h): units, freshness, clamps, the absolute
 *         target built on SR's own clock and the DXR_LEIA_SR_TARGET_TIME
 *         opt-in. Hardware-free and call-free: no SR loader, no SR runtime.
 */

#include "leia_sr_forward_horizon.h"

#include <stdio.h>
#include <stdlib.h>

static int g_failures;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                       \
			g_failures++;                                                                                  \
		}                                                                                                      \
	} while (0)

#define MS_NS (1000ULL * 1000ULL)

static void
test_units(void)
{
	// ns -> us, truncated as the D3D11 arm does.
	CHECK(leia_sr_forward_horizon_us(0) == 0);
	CHECK(leia_sr_forward_horizon_us(999) == 0);
	CHECK(leia_sr_forward_horizon_us(29666667ULL) == 29666);
}

static void
test_fresh(void)
{
	const uint64_t seen = 5000ULL * MS_NS;
	CHECK(leia_sr_forward_fresh(30000, seen, seen));
	CHECK(leia_sr_forward_fresh(30000, seen, seen + 99 * MS_NS));
	CHECK(!leia_sr_forward_fresh(30000, seen, seen + 100 * MS_NS)); // the feed stopped
	CHECK(!leia_sr_forward_fresh(0, seen, seen));                   // "unknown"
	CHECK(!leia_sr_forward_fresh(30000, 0, seen));                  // never set
	CHECK(!leia_sr_forward_fresh(30000, seen + 1, seen));           // from the future
}

static void
test_latency_clamp(void)
{
	CHECK(leia_sr_forward_latency_us(1) == 5000);
	CHECK(leia_sr_forward_latency_us(5000) == 5000);
	CHECK(leia_sr_forward_latency_us(29666) == 29666);
	CHECK(leia_sr_forward_latency_us(60000) == 60000);
	CHECK(leia_sr_forward_latency_us(199000) == 60000);
}

static void
test_target(void)
{
	// SR's clock, whatever its epoch: only now + duration ever reaches SR.
	const uint64_t sr_now = 987654321ULL;
	CHECK(leia_sr_forward_target_us(sr_now, 29666) == sr_now + 29666);
	CHECK(leia_sr_forward_target_us(sr_now, 0) == sr_now);
	CHECK(leia_sr_forward_target_us(sr_now, 400000) == sr_now + 150000); // clamped
	CHECK(leia_sr_forward_target_us(0, 0) == 0);                         // never pushed (the SDK's clear)
	CHECK(leia_sr_forward_target_us(UINT64_MAX - 10, 100) == 0);         // wraps: never pushed

	// As the D3D11 arm: the target is built from the CLAMPED latency, so a
	// runtime horizon above 60 ms lands 60 ms ahead, not 150 ms.
	CHECK(leia_sr_forward_target_us(sr_now, leia_sr_forward_latency_us(leia_sr_forward_horizon_us(120000000ULL))) ==
	      sr_now + LEIA_SR_FORWARD_LATENCY_MAX_US);
	CHECK(leia_sr_forward_target_us(sr_now, leia_sr_forward_latency_us(1)) == sr_now + LEIA_SR_FORWARD_LATENCY_MIN_US);
}

static void
test_opt_in(void)
{
	CHECK(!leia_sr_forward_target_opt_in_value(NULL));
	CHECK(!leia_sr_forward_target_opt_in_value(""));
	CHECK(!leia_sr_forward_target_opt_in_value("0"));
	CHECK(!leia_sr_forward_target_opt_in_value("off"));
	CHECK(!leia_sr_forward_target_opt_in_value("1 ")); // exact, as on Windows
	CHECK(!leia_sr_forward_target_opt_in_value("tru"));
	CHECK(leia_sr_forward_target_opt_in_value("1"));
	CHECK(leia_sr_forward_target_opt_in_value("true"));
	CHECK(leia_sr_forward_target_opt_in_value("TRUE"));
	CHECK(leia_sr_forward_target_opt_in_value("On"));
}

int
main(void)
{
	test_units();
	test_fresh();
	test_latency_clamp();
	test_target();
	test_opt_in();
	if (g_failures != 0) {
		fprintf(stderr, "test_sr_forward_horizon: %d failure(s)\n", g_failures);
		return EXIT_FAILURE;
	}
	printf("test_sr_forward_horizon: all checks passed\n");
	return EXIT_SUCCESS;
}
