/*
 * priority.h - run as background work: nice 19 and the idle I/O class.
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

#ifndef	OANS_PRIORITY_H
#define	OANS_PRIORITY_H

#include <stdbool.h>

/* The I/O scheduling classes of ioprio_set(2), by their kernel numbers. */
enum priority_io_class {
	PRIORITY_IO_NONE = 0,	/* not set: best-effort, level from nice */
	PRIORITY_IO_RT = 1,
	PRIORITY_IO_BE = 2,
	PRIORITY_IO_IDLE = 3,
};

/* The lowest nice value, the one systemd/oans@.service sets. */
#define PRIORITY_LOW_NICE	19

/* The calling thread's priorities, as the kernel reports them. */
struct priority {
	int	nice;		/* -20..19 */
	int	io_class;	/* enum priority_io_class */
	int	io_level;	/* 0..7, for realtime and best-effort */
};

/* What priority_apply() changed, and what it could not. */
struct priority_change {
	bool	nice_lowered;	/* nice was below 19 and is 19 now */
	bool	io_lowered;	/* the I/O class was not idle and is now */
	int	nice_errno;	/* 0, or why reading or setting nice failed */
	int	io_errno;	/* 0, or why reading or setting ioprio failed */
};

/* The calling thread's priorities into *p: 0, or -1 with errno set. */
int priority_get(struct priority *p);

/*
 * With `lower`, drop the calling thread to nice 19 and the idle I/O class, the
 * priority systemd/oans@.service gives a scheduled run; without, change
 * nothing (--priority=normal). Never raises either: what is already that low
 * stays. Linux keeps both per thread and a new thread copies its creator's,
 * so main() calls this before the first thread starts. A failure is not an
 * error: the run goes on at the priority it has, and -v says so. -v also
 * prints the priority the run uses.
 */
struct priority_change priority_apply(bool lower);

#endif	/* OANS_PRIORITY_H */
