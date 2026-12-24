/*
 * report.h - what oans prints on stdout with stdio: the report modes, the
 * help and version, the run's header and its scan summary.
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

#ifndef	OANS_REPORT_H
#define	OANS_REPORT_H

#include <stdbool.h>
#include <stdint.h>

#include "opt.h"

/*
 * The report modes, each on the hashfile named by --hashfile. They answer 0,
 * or nonzero (-1, or a SQLite code passed through) once they printed why.
 */
int list_db_files(char *filename);		/* -L */
int print_hashfile_stats(char *filename);	/* --stats */
int print_hashfile_history(char *filename);	/* --history */
int print_metrics_json(char *filename);		/* --json */
int prune_block_hashes(char *filename);		/* --prune-block-hashes */

/* If this process was started with stdin, stdout or stderr closed (`2>&-`), keep
 * its number from being the next file opened. Call before anything opens one. */
void std_fds_claim(void);

/*
 * Flush stdout; true, with a message on stderr, if any output of this process
 * could not be written. Not for a reader that went away (`oans ... | head`).
 */
bool stdout_lost(void);

void help(void);			/* -h, --help */
void print_version(void);		/* --version */

/* The -v lines a scan run starts with. */
void print_header(const struct options *cfg);

/* model_mem_stats() with SQLite's heap figures. */
void show_mem_stats(void);

/* Scan `fs`'s contention diagnostics; prints nothing unless `on`
 * (DUPEREMOVE_SCAN_STATS set: struct options' scan_stats). */
struct filescan;
void report_scan_stats(const struct filescan *fs, bool on);

/* The walk's skip counters (#145), SCAN_SKIP__COUNT of them, and the
 * snapshot-aware scan's savings: the lines under the scan's summary. */
struct layout_copy_stats;
void report_scan_skips(const uint64_t *skips,
		       const struct layout_copy_stats *copied);

#endif	/* OANS_REPORT_H */
