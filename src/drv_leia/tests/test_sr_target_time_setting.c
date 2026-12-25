// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host test: the TARGET_TIME setting's parse, source order and resolve
 *         rules (absolute weave target by default, DXR_LEIA_SR_TARGET_TIME
 *         and the TARGET_TIME setting as overrides in both directions).
 */

#include "leia_sr_target_time_setting.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                \
			g_failures++;                                                                                  \
		}                                                                                                      \
	} while (0)

static void
check_parse(const char *s, bool ok, enum leia_target_time want)
{
	enum leia_target_time v = LEIA_TARGET_TIME_OFF; // poisoned: parse must always write
	const bool got = leia_target_time_parse(s, &v);
	CHECK(got == ok);
	CHECK(v == want);
}

static void
check_choose(const char *legacy,
             const char *setting,
             enum leia_target_time want,
             enum leia_target_time_source want_src,
             bool want_bad_legacy,
             bool want_bad_setting)
{
	enum leia_target_time_source src = LEIA_TARGET_TIME_SRC_SETTING; // poisoned
	bool bad_legacy = !want_bad_legacy;
	bool bad_setting = !want_bad_setting;
	const enum leia_target_time v = leia_target_time_choose(legacy, setting, &src, &bad_legacy, &bad_setting);
	CHECK(v == want);
	CHECK(src == want_src);
	CHECK(bad_legacy == want_bad_legacy);
	CHECK(bad_setting == want_bad_setting);
}

int
main(void)
{
	// The words, any case, surrounding blanks ignored (a cmd.exe
	// `set X=1 && ...` leaves a trailing space).
	check_parse("auto", true, LEIA_TARGET_TIME_AUTO);
	check_parse("AUTO", true, LEIA_TARGET_TIME_AUTO);
	check_parse("on", true, LEIA_TARGET_TIME_ON);
	check_parse("1", true, LEIA_TARGET_TIME_ON);
	check_parse("true", true, LEIA_TARGET_TIME_ON);
	check_parse("Yes", true, LEIA_TARGET_TIME_ON);
	check_parse("1 ", true, LEIA_TARGET_TIME_ON);
	check_parse("off", true, LEIA_TARGET_TIME_OFF);
	check_parse("0", true, LEIA_TARGET_TIME_OFF);
	check_parse("FALSE", true, LEIA_TARGET_TIME_OFF);
	check_parse("no", true, LEIA_TARGET_TIME_OFF);
	check_parse("\toff\r\n", true, LEIA_TARGET_TIME_OFF);

	// Unset and unknown: false, AUTO. No prefixes, no other numbers.
	check_parse(NULL, false, LEIA_TARGET_TIME_AUTO);
	check_parse("", false, LEIA_TARGET_TIME_AUTO);
	check_parse("  ", false, LEIA_TARGET_TIME_AUTO);
	check_parse("2", false, LEIA_TARGET_TIME_AUTO);
	check_parse("10", false, LEIA_TARGET_TIME_AUTO);
	check_parse("o", false, LEIA_TARGET_TIME_AUTO);
	check_parse("onn", false, LEIA_TARGET_TIME_AUTO);
	check_parse("disable", false, LEIA_TARGET_TIME_AUTO);
	check_parse("o n", false, LEIA_TARGET_TIME_AUTO);

	CHECK(leia_target_time_is_unset(NULL));
	CHECK(leia_target_time_is_unset(""));
	CHECK(leia_target_time_is_unset(" \t"));
	CHECK(!leia_target_time_is_unset("x"));

	// Nothing set: the default, auto.
	check_choose(NULL, NULL, LEIA_TARGET_TIME_AUTO, LEIA_TARGET_TIME_SRC_DEFAULT, false, false);
	check_choose("", "", LEIA_TARGET_TIME_AUTO, LEIA_TARGET_TIME_SRC_DEFAULT, false, false);

	// The legacy variable, both directions.
	check_choose("1", NULL, LEIA_TARGET_TIME_ON, LEIA_TARGET_TIME_SRC_LEGACY_ENV, false, false);
	check_choose("0", NULL, LEIA_TARGET_TIME_OFF, LEIA_TARGET_TIME_SRC_LEGACY_ENV, false, false);
	check_choose("off", NULL, LEIA_TARGET_TIME_OFF, LEIA_TARGET_TIME_SRC_LEGACY_ENV, false, false);

	// The setting, both directions, and explicit auto.
	check_choose(NULL, "off", LEIA_TARGET_TIME_OFF, LEIA_TARGET_TIME_SRC_SETTING, false, false);
	check_choose(NULL, "on", LEIA_TARGET_TIME_ON, LEIA_TARGET_TIME_SRC_SETTING, false, false);
	check_choose(NULL, "auto", LEIA_TARGET_TIME_AUTO, LEIA_TARGET_TIME_SRC_SETTING, false, false);

	// The legacy variable wins over the setting.
	check_choose("1", "off", LEIA_TARGET_TIME_ON, LEIA_TARGET_TIME_SRC_LEGACY_ENV, false, false);
	check_choose("0", "on", LEIA_TARGET_TIME_OFF, LEIA_TARGET_TIME_SRC_LEGACY_ENV, false, false);
	// An empty legacy variable is unset: the setting decides.
	check_choose("", "off", LEIA_TARGET_TIME_OFF, LEIA_TARGET_TIME_SRC_SETTING, false, false);

	// Any other set value is skipped (flagged for one WARN), never read as off.
	check_choose("yes please", NULL, LEIA_TARGET_TIME_AUTO, LEIA_TARGET_TIME_SRC_DEFAULT, true, false);
	check_choose("2", "off", LEIA_TARGET_TIME_OFF, LEIA_TARGET_TIME_SRC_SETTING, true, false);
	check_choose(NULL, "maybe", LEIA_TARGET_TIME_AUTO, LEIA_TARGET_TIME_SRC_DEFAULT, false, true);
	check_choose("x", "y", LEIA_TARGET_TIME_AUTO, LEIA_TARGET_TIME_SRC_DEFAULT, true, true);

	// Resolve: auto follows the runtime's capability; on/off override it.
	CHECK(leia_target_time_resolve(LEIA_TARGET_TIME_AUTO, true));
	CHECK(!leia_target_time_resolve(LEIA_TARGET_TIME_AUTO, false));
	CHECK(leia_target_time_resolve(LEIA_TARGET_TIME_ON, false));
	CHECK(leia_target_time_resolve(LEIA_TARGET_TIME_ON, true));
	CHECK(!leia_target_time_resolve(LEIA_TARGET_TIME_OFF, true));
	CHECK(!leia_target_time_resolve(LEIA_TARGET_TIME_OFF, false));

	// Names.
	CHECK(strcmp(leia_target_time_name(LEIA_TARGET_TIME_AUTO), LEIA_TARGET_TIME_DEFAULT) == 0);
	CHECK(strcmp(leia_target_time_name(LEIA_TARGET_TIME_ON), "on") == 0);
	CHECK(strcmp(leia_target_time_name(LEIA_TARGET_TIME_OFF), "off") == 0);
	CHECK(strcmp(leia_target_time_source_name(LEIA_TARGET_TIME_SRC_LEGACY_ENV), "DXR_LEIA_SR_TARGET_TIME") == 0);

	if (g_failures != 0) {
		fprintf(stderr, "test_sr_target_time_setting: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("test_sr_target_time_setting: OK\n");
	return 0;
}
