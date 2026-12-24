/*
 * scan_config.h - the scan config a hashfile stores (dbfile.h's struct
 * scan_config): which options it carries, how a replay spells them, the
 * replay of a bare `oans --hashfile=X`, and the store after a scan.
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

#ifndef	OANS_SCAN_CONFIG_H
#define	OANS_SCAN_CONFIG_H

#include "cli.h"
#include "dbfile.h"
#include "opt.h"
#include "prune.h"

/*
 * The options a stored scan config carries: a replay copies them into `o`, a
 * run stores them from it. Roots and excludes are the caller's.
 */
void config_from_stored(struct options *o, const struct scan_config *sc);
void config_to_stored(const struct options *o, struct scan_config *sc);

/* The stored options as the command line a replay would use, "-r -d ...", or
 * "(defaults)". The caller frees it. */
char *scan_config_options_str(const struct scan_config *sc);

/*
 * Whether the hashfile, which must exist, has a scan config to replay; false
 * once it said why not. Asked before the hashfile is opened, since the open
 * may create, upgrade or rebuild it, and a refused replay must not.
 */
bool can_replay(char *hashfile);

/*
 * Replay the hashfile's stored scan config into `o` and `replay` (freed by
 * the caller with scan_config_free() either way). Answers 1 when the run must
 * stop, having said why: a stored config it cannot read, none stored, a
 * stored --exclude that no longer parses, or none of the roots left. On 0,
 * replay->roots holds the roots that still exist. `away` gets the others
 * (#146), and the roots that are an empty directory: whatever the hashfile
 * holds of them is not to be pruned (prune.h).
 */
int replay_scan_config(struct dbhandle *db, struct options *o,
		       struct scan_config *replay, struct prune_keep *away);

/* Store this run's options, roots and --exclude patterns, for a later
 * replay. Best-effort: a failure is a warning. */
void persist_scan_config(const struct run_request *req,
			 struct dbhandle *db, char **roots, int nroots);

#endif	/* OANS_SCAN_CONFIG_H */
