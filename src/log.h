/*
 * log.h - every diagnostic oans prints, and where it goes.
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

#ifndef	OANS_LOG_H
#define	OANS_LOG_H

#include <stdarg.h>
#include <stdio.h>

extern int verbose;
extern int debug;
extern int quiet;

/*
 * Where a message goes. Without a sink, straight to `stream`. The front end
 * installs progress_printer.c's sink, which prints above the live progress block
 * when one is up (#179); this layer cannot know about the block, and must not:
 * everything prints through it, the progress code included.
 */
typedef void (*log_sink_fn)(FILE *stream, const char *fmt, va_list args);

/* Set before any thread starts; NULL restores the plain print. */
void log_set_sink(log_sink_fn sink);

/*
 * One call is one message: pass whole lines, since a sink may redraw the
 * block between two calls. errno is preserved; see log.c for why.
 */
void log_printf(FILE *stream, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

/*
 * Two of these names are also libc's. `dprintf(3)` is POSIX and `vprintf(3)`
 * is C89, and glibc turns both into macros in bits/stdio2.h *when
 * _FORTIFY_SOURCE is on* - which needs optimization, so a -O0 build never sees
 * them. clang then reports -Wmacro-redefined and -Werror stops the build; gcc
 * does not. That combination went unbuilt for as long as WERROR=1 was
 * silently dropping -O2 (see scripts/lint-build-flags.py), which is why this
 * only surfaced now.
 *
 * Undefining first is safe here rather than merely quiet: every `dprintf(` in
 * the tree is this macro - format string first - and nothing calls POSIX
 * dprintf(fd, ...) or C vprintf(fmt, ap). Shadowing two libc names is still a
 * trap for whoever wants the real ones one day; renaming them is a
 * tree-wide change and belongs in its own commit, not in a build fix.
 */
#undef dprintf
#undef vprintf

/*
 * do { } while (0), not a bare `if`: `if (x) vprintf(...); else ...` bound the
 * `else` to the macro's own `if`, so it ran whenever -v was off.
 */
#define dprintf(format, ...) do {					\
		if (debug)						\
			log_printf(stdout, format, ##__VA_ARGS__);	\
	} while (0)
#define vprintf(format, ...) do {					\
		if (verbose)						\
			log_printf(stdout, format, ##__VA_ARGS__);	\
	} while (0)
#define qprintf(format, ...) do {					\
		if (!quiet)						\
			log_printf(stdout, format, ##__VA_ARGS__);	\
	} while (0)
#define eprintf(format, ...) log_printf(stderr, format, ##__VA_ARGS__)

void print_stack_trace(void);

/* Print where, a stack trace, and abort(). Out of line: an abort_on() is in
 * nearly every function, and its cold path used to be inlined into each. */
void abort_at(const char *file, int line)
	__attribute__((noreturn, cold));

#define	abort_lineno()	abort_at(__FILE__, __LINE__)

#define abort_on(condition) do {					\
		if (__builtin_expect(!!(condition), 0))			\
			abort_at(__FILE__, __LINE__);			\
	} while (0)

#endif	/* OANS_LOG_H */
