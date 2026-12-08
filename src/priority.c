/*
 * priority.c - run as background work: nice 19 and the idle I/O class.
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

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "priority.h"

/*
 * ioprio_set(2) and ioprio_get(2) have no glibc wrapper. The constants are
 * <linux/ioprio.h>'s, which older kernel headers lack and newer ones spell as
 * an enum, so they are not taken from there.
 */
#define OANS_IOPRIO_WHO_PROCESS		1
#define OANS_IOPRIO_CLASS_SHIFT		13
/* The level's 3 bits; since Linux 6.5 the bits above carry hints. */
#define OANS_IOPRIO_LEVEL_MASK		7
#define OANS_IOPRIO_VALUE(class, data)	\
	(((class) << OANS_IOPRIO_CLASS_SHIFT) | (data))

#define PRIORITY_LOW_NICE	19

/* The I/O scheduling classes of ioprio_set(2), by their kernel numbers. */
enum priority_io_class {
	PRIORITY_IO_NONE = 0,	/* not set: best-effort, level from nice */
	PRIORITY_IO_RT = 1,
	PRIORITY_IO_BE = 2,
	PRIORITY_IO_IDLE = 3,
};

/* Not SCHED_IDLE: .claude/rules/priority.md says why. */
int priority_lower(void)
{
	int err = 0;

	/* who == 0: the calling thread; threads started later copy it. */
	if (setpriority(PRIO_PROCESS, 0, PRIORITY_LOW_NICE))
		err = errno;
	if (syscall(SYS_ioprio_set, OANS_IOPRIO_WHO_PROCESS, 0,
		    OANS_IOPRIO_VALUE(PRIORITY_IO_IDLE, 0)))
		err = errno;
	return err;
}

static const char *io_class_name(int io_class)
{
	switch (io_class) {
	case PRIORITY_IO_NONE:
		return "none";
	case PRIORITY_IO_RT:
		return "realtime";
	case PRIORITY_IO_BE:
		return "best-effort";
	case PRIORITY_IO_IDLE:
		return "idle";
	}
	return "unknown";
}

void priority_describe(char *buf, size_t len)
{
	char level[16] = "";
	int nice, io, io_class;

	/* -1 is a valid nice value: only errno tells it from a failure. */
	errno = 0;
	nice = getpriority(PRIO_PROCESS, 0);
	if (nice == -1 && errno)
		goto fail;
	io = (int)syscall(SYS_ioprio_get, OANS_IOPRIO_WHO_PROCESS, 0);
	if (io < 0)
		goto fail;
	io_class = io >> OANS_IOPRIO_CLASS_SHIFT;
	if (io_class == PRIORITY_IO_RT || io_class == PRIORITY_IO_BE)
		snprintf(level, sizeof(level), " %d",
			 io & OANS_IOPRIO_LEVEL_MASK);
	snprintf(buf, len, "nice %d, I/O class %s%s", nice,
		 io_class_name(io_class), level);
	return;
fail:
	snprintf(buf, len, "unknown (%s)", strerror(errno));
}
