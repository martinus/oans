/*
 * cli.h - the command line, and the run's configuration it starts.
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

#ifndef	OANS_CLI_H
#define	OANS_CLI_H

#include <stdbool.h>

#include "opt.h"
#include "dbfile.h"
#include "file_scan.h"
#include "find_dupes.h"

/* What the run is asked to do. The report modes are mutually exclusive. */
enum run_mode {
	RUN_SCAN = 0,		/* scan the operands (or replay), dedupe with -d */
	RUN_LIST,		/* -L */
	RUN_REMOVE,		/* -R <file>... */
	RUN_STATS,		/* --stats */
	RUN_HISTORY,		/* --history */
	RUN_JSON,		/* --json */
	RUN_PRUNE_BLOCKS,	/* --prune-block-hashes */
};

/*
 * What cli_parse() hands main(). `opts` is mutable only until main() froze
 * it: the replay of a stored scan config and apply_storage_defaults() still
 * amend it, nothing after them.
 */
struct run_request {
	struct options	opts;
	enum run_mode	mode;
	char		**files;	/* the operands: argv's tail, not copied */
	int		nfiles;		/* 0 for a bare replay */
	bool		stdin_list;	/* the one operand is '-': read the list */
	bool		no_color;	/* --no-color */
	/* The user's --exclude patterns in order, for the stored scan config
	 * (the hashfile's own sidecars are re-derived each run). Owned. */
	char		**excludes;
	int		nexcludes;
};

/*
 * What main() does next. -h/--help and --version end the parse where they
 * stand; main() prints them (stdout, the front end's) and exits 0.
 */
enum cli_status {
	CLI_RUN,		/* go on with the request */
	CLI_HELP,		/* print the help */
	CLI_VERSION,		/* print the version */
	CLI_EXIT_FAILURE,	/* a usage error, already printed: exit 1 */
};

/*
 * Parse argv into `req` (zeroed by the caller), printing every error as oans
 * always has (through log.h, and getopt's own). Besides `req` it sets what the
 * lower layers keep for themselves: blocksize (-b), verbose/debug/quiet, and
 * the exclude set (each --exclude, then the hashfile and its -wal/-shm).
 */
enum cli_status cli_parse(int argc, char **argv, struct run_request *req);

/* Free what cli_parse() allocated; `req` may be partly filled. */
void run_request_free(struct run_request *req);

/*
 * The stored scan config and the options it carries (dbfile.h's scan_config):
 * a replay copies them into `o`, a run stores them from it. Roots and
 * excludes are the caller's.
 */
void config_from_stored(struct options *o, const struct scan_config *sc);
void config_to_stored(const struct options *o, struct scan_config *sc);

/*
 * Resolve the storage-derived defaults once the roots are known: the scan-ETA
 * rotational weight always, io_threads only when --io-threads was not given.
 * `root` is NULL for a file list on stdin (unknown media). The last write to
 * the config before main() freezes it.
 */
void apply_storage_defaults(struct options *o, const char *root);

/* The slices of the frozen config each layer gets, built when it starts. */
struct filescan_params config_scan_params(const struct options *cfg);
struct search_params config_search_params(const struct options *cfg);

#endif	/* OANS_CLI_H */
