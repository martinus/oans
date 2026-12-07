/*
 * log.c - every diagnostic oans prints, and where it goes. The verbosity
 * globals came from debug.c, print_stack_trace() from util.c.
 *
 * Copyright (C) 2016 SUSE.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * Authors: Mark Fasheh <mfasheh@suse.de>
 */
#include <errno.h>
#ifdef __GLIBC__
#include <execinfo.h>
#endif
#include <stdlib.h>

#include "log.h"

int verbose = 0;
int debug = 0;
int quiet = 0;

static log_sink_fn log_sink;

void log_set_sink(log_sink_fn sink)
{
	log_sink = sink;
}

void log_printf(FILE *stream, const char *fmt, ...)
{
	va_list args;
	/*
	 * Callers print an error and then count it by errno - `eprintf(...,
	 * strerror(errno)); filescan_count_errno_skip(stats, errno);` is the
	 * idiom in two dozen places - and stdio, a sink's redraw buffer and free() are
	 * all free to change errno. A permission error then counted as
	 * "unreadable".
	 */
	int saved_errno = errno;

	va_start(args, fmt);
	if (log_sink)
		log_sink(stream, fmt, args);
	else
		vfprintf(stream, fmt, args);
	va_end(args);
	errno = saved_errno;
}

void print_stack_trace(void)
{
	void *trace[16];
	char **messages = (char **)NULL;
	int i, trace_size = 0;

#ifdef __GLIBC__
	trace_size = backtrace(trace, 16);
	messages = backtrace_symbols(trace, trace_size);
	printf("[stack trace follows]\n");
	for (i=0; i < trace_size; i++)
		printf("%s\n", messages[i]);
	free(messages);
#endif
}

void abort_at(const char *file, int line)
{
	printf("ERROR: %s:%d\n", file, line);
	print_stack_trace();
	abort();
}
