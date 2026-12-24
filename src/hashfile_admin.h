/*
 * hashfile_admin.h - changing the hashfile without a scan.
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

#ifndef	OANS_HASHFILE_ADMIN_H
#define	OANS_HASHFILE_ADMIN_H

#include <stdbool.h>

/*
 * Whether the hashfile exists. A mode that only makes sense on an existing one
 * asks first, since opening one creates it (#284); when it is missing, this
 * prints "Error: <what>, and there is no hashfile ..." and answers false.
 */
bool hashfile_exists(const char *hashfile, const char *what);

/*
 * Run cb on every line of stdin, the newline stripped, until cb answers
 * nonzero; answers what cb last did, or -1 (printed) when stdin could not be
 * read to its end.
 */
int for_each_stdin_line(int (*cb)(char *line, void *arg), void *arg);

/* Say that the list on stdin could not be read, and why (an errno). */
void stdin_unreadable(int err);

/*
 * -R: remove each named path from the hashfile, or with stdin_list each path
 * on stdin. Answers 0, 1 when a path was not in it, -1 on an error.
 */
int rm_db_files(char *hashfile, bool stdin_list, int numfiles, char **files);

#endif	/* OANS_HASHFILE_ADMIN_H */
