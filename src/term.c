/*
 * term.c - what reaches a terminal: colours, escaping untrusted names, and
 * human-readable numbers. Moved out of util.c.
 *
 * Copyright (C) 2014 SUSE except where noted.  All rights reserved.
 *
 * Code taken from btrfs-progs/util.c is:
 * Copyright (C) 2007 Oracle.  All rights reserved.
 * Copyright (C) 2008 Morey Roof.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <glib.h>

#include "term.h"
#include "util.h"

const char *col_reset = "", *col_bold = "", *col_dim = "";
const char *col_red = "", *col_green = "", *col_yellow = "";
const char *col_blue = "", *col_cyan = "";
const char *col_magenta = "";

void color_init(bool disable)
{
	if (disable || !isatty(STDOUT_FILENO))
		return;	/* leave every color string empty */

	col_reset = "\033[0m"; col_bold = "\033[1m"; col_dim = "\033[2m";
	col_red = "\033[31m"; col_green = "\033[32m"; col_yellow = "\033[33m";
	col_blue = "\033[34m"; col_cyan = "\033[36m"; col_magenta = "\033[35m";
}

/* Compact human-readable duration: "45s", "2m14s", "1h03m". */
int human_duration_snprintf(double seconds, char *str, size_t str_bytes)
{
	unsigned long s = (unsigned long)(seconds + 0.5);

	if (str_bytes == 0)
		return 0;
	if (s < 60)
		return snprintf(str, str_bytes, "%lus", s);
	if (s < 3600)
		return snprintf(str, str_bytes, "%lum%02lus", s / 60, s % 60);
	return snprintf(str, str_bytes, "%luh%02lum", s / 3600, (s % 3600) / 60);
}

/* Group digits in threes with a ',' separator: 2505166 -> "2,505,166". */
int group_u64_snprintf(uint64_t n, char *str, size_t str_bytes)
{
	char tmp[21];		/* up to 20 digits for UINT64_MAX, plus NUL */
	int len, i, out = 0;

	if (str_bytes == 0)
		return 0;
	len = snprintf(tmp, sizeof(tmp), "%"PRIu64, n);
	for (i = 0; i < len && (size_t)out < str_bytes - 1; i++) {
		if (i > 0 && (len - i) % 3 == 0 && (size_t)out < str_bytes - 1)
			str[out++] = ',';
		if ((size_t)out < str_bytes - 1)
			str[out++] = tmp[i];
	}
	str[out] = '\0';
	return out;
}

/* Human-readable size (KiB/MiB/...); pretty_size_snprintf prints raw bytes. */
int human_size_snprintf(uint64_t size, char *str, size_t str_bytes)
{
	static const char * const units[] = { "B", "KiB", "MiB", "GiB",
					      "TiB", "PiB", "EiB" };
	unsigned int u = 0;
	double v = (double)size;

	if (str_bytes == 0)
		return 0;
	while (v >= 1024.0 && u < ARRAY_SIZE(units) - 1) {
		v /= 1024.0;
		u++;
	}
	if (u == 0)
		return snprintf(str, str_bytes, "%"PRIu64" B", size);
	return snprintf(str, str_bytes, "%.1f %s", v, units[u]);
}

int pretty_size_snprintf(uint64_t size, char *str, size_t str_bytes)
{
	return snprintf(str, str_bytes, "%"PRIu64, size);
}

/*
 * Render one control byte into `buf` (at least SANITIZE_CTRL_MAX bytes) and
 * return how many characters it took. Not NUL-terminated.
 */
static size_t escape_ctrl_byte(unsigned char c, char *buf)
{
	static const char hex[] = "0123456789abcdef";

	switch (c) {
	case '\t': memcpy(buf, "\\t", 2); return 2;
	case '\n': memcpy(buf, "\\n", 2); return 2;
	case '\r': memcpy(buf, "\\r", 2); return 2;
	}

	buf[0] = '\\';
	buf[1] = 'x';
	buf[2] = hex[c >> 4];
	buf[3] = hex[c & 0xf];
	return 4;
}

size_t ctrl_seq_len(const unsigned char *p, unsigned char *cp)
{
	if (*p < 0x20 || *p == 0x7f) {
		*cp = *p;
		return 1;
	}
	/* A C1 control, which UTF-8 spells in two bytes; name it by its code
	 * point, not by either byte. */
	if (p[0] == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) {
		*cp = p[1];
		return 2;
	}
	return 0;
}

size_t utf8_seq_len(const unsigned char *p)
{
	unsigned char lo = 0x80, hi = 0xbf;
	size_t n, i;

	if (p[0] < 0x80)
		return 1;
	if (p[0] >= 0xc2 && p[0] <= 0xdf)
		n = 2;
	else if (p[0] >= 0xe0 && p[0] <= 0xef)
		n = 3;
	else if (p[0] >= 0xf0 && p[0] <= 0xf4)
		n = 4;
	else
		return 0;	/* continuation, overlong lead C0/C1, or F5+ */

	/* The lead bytes whose second byte has a narrower range. */
	switch (p[0]) {
	case 0xe0: lo = 0xa0; break;	/* overlong below U+0800 */
	case 0xed: hi = 0x9f; break;	/* UTF-16 surrogates */
	case 0xf0: lo = 0x90; break;	/* overlong below U+10000 */
	case 0xf4: hi = 0x8f; break;	/* past U+10FFFF */
	}
	if (p[1] < lo || p[1] > hi)
		return 0;
	for (i = 2; i < n; i++)
		if (p[i] < 0x80 || p[i] > 0xbf)
			return 0;
	return n;
}

bool has_ctrl(const char *s)
{
	const unsigned char *p = (const unsigned char *)s;
	unsigned char cp;

	for (; *p; p++)
		if (ctrl_seq_len(p, &cp))
			return true;
	return false;
}

void sanitize_ctrl(const char *in, char *out, size_t out_sz)
{
	const unsigned char *p = (const unsigned char *)in;
	size_t o = 0;

	if (out_sz == 0)
		return;

	while (*p) {
		unsigned char cp;
		size_t n = ctrl_seq_len(p, &cp);

		if (!n) {
			/* Copy the whole run of safe bytes at once - which for
			 * a real name is the entire string. */
			const unsigned char *run = p;
			size_t len;

			do {
				p++;
			} while (*p && !ctrl_seq_len(p, &cp));

			len = (size_t)(p - run);
			if (len > out_sz - o - 1)
				len = out_sz - o - 1;
			memcpy(out + o, run, len);
			o += len;
			if (o + 1 == out_sz)
				break;		/* buffer full */
		} else {
			char esc[SANITIZE_CTRL_MAX];
			size_t len = escape_ctrl_byte(cp, esc);

			/* Stop before splitting an escape rather than emitting
			 * half of one. */
			if (o + len + 1 > out_sz)
				break;
			memcpy(out + o, esc, len);
			o += len;
			p += n;
		}
	}
	out[o] = '\0';
}

char *path_for_display(const char *path)
{
	size_t sz;
	char *out;

	/* Every real name takes this exit: one exact-sized copy instead of a
	 * 4x over-allocation and a per-byte loop. */
	if (!has_ctrl(path))
		return strdup(path);

	sz = SANITIZE_CTRL_MAX * strlen(path) + 1;
	out = malloc(sz);
	if (out)
		sanitize_ctrl(path, out, sz);
	return out;
}

/* Characters no shell gives a meaning, anywhere in a word. */
static bool shell_plain(const char *s)
{
	return *s && !s[strspn(s, "abcdefghijklmnopqrstuvwxyz"
				  "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
				  "0123456789_@%+=:,./-")];
}

char *shell_quote(const char *s)
{
	const unsigned char *p = (const unsigned char *)s;
	bool ansi = has_ctrl(s);
	unsigned char cp;
	GString *q;

	if (shell_plain(s))
		return strdup(s);

	q = g_string_new(ansi ? "$'" : "'");
	while (*p) {
		size_t ctrl = ctrl_seq_len(p, &cp);

		/* Three octal digits, so a digit after it is not part of it. */
		for (size_t i = 0; i < ctrl; i++)
			g_string_append_printf(q, "\\%03o", *p++);
		if (ctrl)
			continue;
		if (*p == '\'')
			g_string_append(q, ansi ? "\\'" : "'\\''");
		else if (*p == '\\' && ansi)
			g_string_append(q, "\\\\");
		else
			g_string_append_c(q, (char)*p);
		p++;
	}
	g_string_append_c(q, '\'');
	return g_string_free(q, FALSE);
}
