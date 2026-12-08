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

#include <stddef.h>

/*
 * Set the calling thread to nice 19 and the idle I/O class, what
 * systemd/oans@.service sets. Both are the floor, so this never raises
 * either. Returns 0, or the errno of a call that failed (both are tried).
 */
int priority_lower(void);

/*
 * The calling thread's priority as text: "nice 19, I/O class idle",
 * "nice 0, I/O class best-effort 5", or "unknown (<strerror>)".
 */
void priority_describe(char *buf, size_t len);

#endif	/* OANS_PRIORITY_H */
