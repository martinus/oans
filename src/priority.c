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
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "debug.h"

#include "priority.h"

/*
 * ioprio_set(2) and ioprio_get(2) have no glibc wrapper. The constants are
 * <linux/ioprio.h>'s, which older kernel headers lack and newer ones spell as
 * an enum, so they are not taken from there.
 */
#define OANS_IOPRIO_WHO_PROCESS		1
#define OANS_IOPRIO_CLASS_SHIFT		13
/*
 * The level is the data field's low 3 bits: since Linux 6.5 the bits above
 * it carry hints, which an inherited value may have set.
 */
#define OANS_IOPRIO_LEVEL_MASK		7
#define OANS_IOPRIO_VALUE(class, data)	\
	(((class) << OANS_IOPRIO_CLASS_SHIFT) | (data))

int priority_get(struct priority *p)
{
	int io;

	/* -1 is a valid nice value: only errno tells it from a failure. */
	errno = 0;
	p->nice = getpriority(PRIO_PROCESS, 0);
	if (p->nice == -1 && errno)
		return -1;
	io = (int)syscall(SYS_ioprio_get, OANS_IOPRIO_WHO_PROCESS, 0);
	if (io < 0)
		return -1;
	p->io_class = io >> OANS_IOPRIO_CLASS_SHIFT;
	p->io_level = io & OANS_IOPRIO_LEVEL_MASK;
	return 0;
}

/*
 * Lower what is above the target. Both calls act on the calling thread only
 * (who == 0): the threads created after it copy the new values.
 *
 * Not SCHED_IDLE: a worker inside FIDEDUPERANGE holds the btrfs locks of
 * both inodes, and a thread that gets no CPU while it holds them stalls
 * every other process waiting on those inodes.
 */
static struct priority_change priority_lower(void)
{
	struct priority_change c = {0};
	struct priority p;

	if (priority_get(&p)) {
		c.nice_errno = c.io_errno = errno;
		return c;
	}
	if (p.nice < PRIORITY_LOW_NICE) {
		if (setpriority(PRIO_PROCESS, 0, PRIORITY_LOW_NICE))
			c.nice_errno = errno;
		else
			c.nice_lowered = true;
	}
	if (p.io_class != PRIORITY_IO_IDLE) {
		if (syscall(SYS_ioprio_set, OANS_IOPRIO_WHO_PROCESS, 0,
			    OANS_IOPRIO_VALUE(PRIORITY_IO_IDLE, 0)))
			c.io_errno = errno;
		else
			c.io_lowered = true;
	}
	return c;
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

struct priority_change priority_apply(bool lower)
{
	struct priority_change c = {0};
	struct priority p;
	const char *why;

	if (lower) {
		c = priority_lower();
		if (c.nice_errno)
			vprintf("Could not lower the CPU priority to nice %d: "
				"%s\n", PRIORITY_LOW_NICE,
				strerror(c.nice_errno));
		if (c.io_errno)
			vprintf("Could not set the idle I/O class: %s\n",
				strerror(c.io_errno));
	}
	if (!verbose)
		return c;

	if (!lower)
		why = "--priority=normal: as inherited";
	else if (c.nice_lowered || c.io_lowered)
		why = "lowered; --priority=normal keeps the inherited one";
	else
		why = "as inherited";
	if (priority_get(&p)) {
		vprintf("Priority: unknown (%s)\n", strerror(errno));
		return c;
	}
	if (p.io_class == PRIORITY_IO_RT || p.io_class == PRIORITY_IO_BE)
		vprintf("Priority: nice %d, I/O class %s %d (%s)\n", p.nice,
			io_class_name(p.io_class), p.io_level, why);
	else
		vprintf("Priority: nice %d, I/O class %s (%s)\n", p.nice,
			io_class_name(p.io_class), why);
	return c;
}
