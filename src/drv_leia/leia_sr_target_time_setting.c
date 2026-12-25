// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The TARGET_TIME setting's parse / choose / resolve rules. Plain C,
 *         no SR or runtime types; host-tested by
 *         tests/test_sr_target_time_setting.c.
 * @ingroup drv_leia
 */

#include "leia_sr_target_time_setting.h"

#include <stddef.h>

static bool
is_blank(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static char
lower_ascii(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* Does [s, s+n) equal the lower-case word @p w, ignoring case? */
static bool
word_eq(const char *s, size_t n, const char *w)
{
	size_t i = 0;
	for (; i < n; i++) {
		if (w[i] == '\0' || lower_ascii(s[i]) != w[i]) {
			return false;
		}
	}
	return w[i] == '\0';
}

/* Trim blanks: returns the first non-blank char and its length in @p out_n. */
static const char *
trim(const char *s, size_t *out_n)
{
	while (is_blank(*s)) {
		s++;
	}
	size_t n = 0;
	while (s[n] != '\0') {
		n++;
	}
	while (n > 0 && is_blank(s[n - 1])) {
		n--;
	}
	*out_n = n;
	return s;
}

bool
leia_target_time_is_unset(const char *s)
{
	if (s == NULL) {
		return true;
	}
	size_t n = 0;
	(void)trim(s, &n);
	return n == 0;
}

bool
leia_target_time_parse(const char *s, enum leia_target_time *out)
{
	*out = LEIA_TARGET_TIME_AUTO;
	if (s == NULL) {
		return false;
	}
	size_t n = 0;
	s = trim(s, &n);
	if (n == 0) {
		return false;
	}
	if (word_eq(s, n, "auto")) {
		*out = LEIA_TARGET_TIME_AUTO;
		return true;
	}
	if (word_eq(s, n, "on") || word_eq(s, n, "1") || word_eq(s, n, "true") || word_eq(s, n, "yes")) {
		*out = LEIA_TARGET_TIME_ON;
		return true;
	}
	if (word_eq(s, n, "off") || word_eq(s, n, "0") || word_eq(s, n, "false") || word_eq(s, n, "no")) {
		*out = LEIA_TARGET_TIME_OFF;
		return true;
	}
	return false;
}

enum leia_target_time
leia_target_time_choose(const char *legacy_env,
                        const char *setting,
                        enum leia_target_time_source *out_source,
                        bool *out_bad_legacy,
                        bool *out_bad_setting)
{
	enum leia_target_time v = LEIA_TARGET_TIME_AUTO;
	enum leia_target_time_source src = LEIA_TARGET_TIME_SRC_DEFAULT;
	bool bad_legacy = false;
	bool bad_setting = false;

	if (!leia_target_time_is_unset(legacy_env)) {
		if (leia_target_time_parse(legacy_env, &v)) {
			src = LEIA_TARGET_TIME_SRC_LEGACY_ENV;
		} else {
			bad_legacy = true;
		}
	}
	if (src == LEIA_TARGET_TIME_SRC_DEFAULT && !leia_target_time_is_unset(setting)) {
		if (leia_target_time_parse(setting, &v)) {
			src = LEIA_TARGET_TIME_SRC_SETTING;
		} else {
			bad_setting = true;
		}
	}
	if (src == LEIA_TARGET_TIME_SRC_DEFAULT) {
		v = LEIA_TARGET_TIME_AUTO;
	}

	if (out_source != NULL) {
		*out_source = src;
	}
	if (out_bad_legacy != NULL) {
		*out_bad_legacy = bad_legacy;
	}
	if (out_bad_setting != NULL) {
		*out_bad_setting = bad_setting;
	}
	return v;
}

bool
leia_target_time_resolve(enum leia_target_time mode, bool runtime_reports_panel_timing)
{
	switch (mode) {
	case LEIA_TARGET_TIME_ON: return true;
	case LEIA_TARGET_TIME_OFF: return false;
	case LEIA_TARGET_TIME_AUTO:
	default: return runtime_reports_panel_timing;
	}
}

const char *
leia_target_time_name(enum leia_target_time mode)
{
	switch (mode) {
	case LEIA_TARGET_TIME_ON: return "on";
	case LEIA_TARGET_TIME_OFF: return "off";
	case LEIA_TARGET_TIME_AUTO:
	default: return "auto";
	}
}

const char *
leia_target_time_source_name(enum leia_target_time_source src)
{
	switch (src) {
	case LEIA_TARGET_TIME_SRC_LEGACY_ENV: return LEIA_TARGET_TIME_LEGACY_ENV;
	case LEIA_TARGET_TIME_SRC_SETTING: return "setting " LEIA_TARGET_TIME_KEY;
	case LEIA_TARGET_TIME_SRC_DEFAULT:
	default: return "default";
	}
}
