/*
 * hashfile_admin.c - changing the hashfile without a scan: -R, and the
 * checks and stdin reading the other hashfile commands share.
 *
 * Copyright (C) 2013 SUSE.  All rights reserved.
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
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "dbfile.h"
#include "dbfile_report.h"
#include "debug.h"
#include "term.h"
#include "util.h"

#include "hashfile_admin.h"

/*
 * Opening a hashfile creates it, so a mode that only makes sense on an
 * existing one checks first: a typo in the path used to leave an empty
 * hashfile behind (#284). Prints why and answers false when it is missing.
 */
bool hashfile_exists(const char *hashfile, const char *what)
{
	/* longpath-ok: the hashfile itself. */
	if (access(hashfile, F_OK) == 0)
		return true;
	/* escape-ok: oans's own --hashfile argument. */
	eprintf("Error: %s, and there is no hashfile %s: %s\n", what,
		hashfile, strerror(errno));
	return false;
}

void stdin_unreadable(int err)
{
	eprintf("Error: cannot read the list on standard input: %s\n",
		strerror(err));
}

/*
 * Run cb on every line read from stdin, with the trailing newline stripped.
 * A nonzero cb return stops the loop and is passed through.
 *
 * No length limit here: whether a path is too long is the consumer's business.
 * -R only DELETEs a row by name, which has no length bound, so bounding it here
 * meant a path the scan could store was one -R could never remove -- and
 * `oans -L | oans -R -` silently dropped exactly the deep files #117 added.
 * scan_file() applies its own limit, since it needs a realpath() buffer.
 *
 * A list that could not be read to its end (a directory on stdin, an I/O
 * error) is an error, not a short list. The line it broke off in is dropped:
 * a path cut short names another file.
 */
int for_each_stdin_line(int (*cb)(char *line, void *arg), void *arg)
{
	_cleanup_(freep) char *line = NULL;
	size_t buflen = 0;
	ssize_t len;
	int ret = 0;

	while (!ret) {
		errno = 0;
		len = getline(&line, &buflen, stdin);
		if (ferror(stdin) || (len == -1 && !feof(stdin))) {
			stdin_unreadable(errno);
			return -1;
		}
		if (len == -1)
			break;
		if (len > 0 && line[len - 1] == '\n')
			line[--len] = '\0';

		ret = cb(line, arg);
	}
	return ret;
}

/*
 * Remove one path from the hashfile, spelled the way the walk stores it:
 * absolute, with symlinks resolved. Answers 0 when a row went, 1 when the
 * hashfile had none (#282: a relative path used to say "Removed" and remove
 * nothing), and -1 on a database error.
 */
static int rm_one(struct dbhandle *db, const char *name)
{
	_cleanup_(freep) char *abs = absolute_path(name);
	declare_display_path(disp, abs);

	int removed = dbfile_remove_file_checked(db, abs);

	if (removed < 0)
		return -1;
	if (removed == 0) {
		eprintf("\"%s\" is not in the hashfile\n", disp);
		return 1;
	}
	vprintf("Removed \"%s\" from hashfile.\n", disp);
	return 0;
}

/* One -R run: the hashfile, and the status of its first failure. */
struct rm_run {
	struct dbhandle	*db;
	int		status;
};

static int rm_one_path(char *path, void *arg)
{
	struct rm_run *rm = arg;
	int ret = rm_one(rm->db, path);

	if (ret && !rm->status)
		rm->status = ret < 0 ? -1 : 1;
	return 0;
}

int rm_db_files(char *hashfile, int numfiles, char **files)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	struct rm_run rm = {0};

	if (!hashfile_exists(hashfile, "nothing to remove"))
		return -1;
	db = dbfile_open_handle(hashfile);
	if (!db) {
		eprintf("Error: Could not open \"%s\"\n", hashfile);
		return -1;
	}

	rm.db = db;
	/* As for a scan: beside other paths, "-" is a file of that name. */
	if (numfiles == 1 && strcmp(files[0], "-") == 0) {
		if (for_each_stdin_line(rm_one_path, &rm))
			return -1;
		return rm.status;
	}
	for (int i = 0; i < numfiles; i++)
		rm_one_path(files[i], &rm);
	return rm.status;
}
