/*
 * scan_config.c - the scan config a hashfile stores: which options it
 * carries, how a replay spells them, the replay itself and the store.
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
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <glib.h>

#include "dbfile.h"
#include "debug.h"
#include "exclude.h"
#include "term.h"
#include "util.h"

#include "scan_config.h"

void config_from_stored(struct options *o, const struct scan_config *sc)
{
	o->run_dedupe = sc->run_dedupe;
	o->recurse_dirs = sc->recurse;
	o->skip_zeroes = sc->skip_zeroes;
	o->skip_readonly_subvols = sc->skip_readonly_subvols;
	o->only_whole_files = sc->only_whole_files;
	o->do_block_hash = sc->do_block_hash;
	o->dedupe_same_file = sc->dedupe_same_file;
	o->min_filesize = sc->min_filesize;
	o->max_filesize = sc->max_filesize;
}

void config_to_stored(const struct options *o, struct scan_config *sc)
{
	sc->run_dedupe = o->run_dedupe;
	sc->recurse = o->recurse_dirs;
	sc->skip_zeroes = o->skip_zeroes;
	sc->skip_readonly_subvols = o->skip_readonly_subvols;
	sc->only_whole_files = o->only_whole_files;
	sc->do_block_hash = o->do_block_hash;
	sc->dedupe_same_file = o->dedupe_same_file;
	sc->min_filesize = o->min_filesize;
	sc->max_filesize = o->max_filesize;
}

/*
 * Render a stored scan config's options as the CLI string a replay would use
 * ("-r -d --min-filesize=... --dedupe-options=..."), or "(defaults)" if none.
 * Kept next to the other scan-config policy so the flag spellings stay in one
 * place. Caller frees the result.
 */
char *scan_config_options_str(const struct scan_config *sc)
{
	GString *s = g_string_new(NULL);
	const char *dtok[3];
	int nd = 0, j;

	if (sc->recurse)
		g_string_append(s, "-r ");
	if (sc->run_dedupe)
		g_string_append(s, "-d ");
	if (sc->skip_zeroes)
		g_string_append(s, "--skip-zeroes ");
	if (sc->skip_readonly_subvols)
		g_string_append(s, "--skip-readonly-subvols ");
	if (sc->min_filesize > 1)
		g_string_append_printf(s, "--min-filesize=%"PRIu64" ", sc->min_filesize);
	if (sc->max_filesize)
		g_string_append_printf(s, "--max-filesize=%"PRIu64" ", sc->max_filesize);

	if (sc->only_whole_files)
		dtok[nd++] = "only_whole_files";
	if (sc->do_block_hash)
		dtok[nd++] = "partial";
	if (!sc->dedupe_same_file)
		dtok[nd++] = "nosame";
	if (nd) {
		g_string_append(s, "--dedupe-options=");
		for (j = 0; j < nd; j++)
			g_string_append_printf(s, "%s%s", j ? "," : "", dtok[j]);
	}

	if (s->len && s->str[s->len - 1] == ' ')
		g_string_truncate(s, s->len - 1);
	if (!s->len)
		g_string_append(s, "(defaults)");
	return g_string_free(s, FALSE);		/* hand the buffer to the caller */
}

/* Apply a replayed scan config to the run's config (see scan_config). */
static int apply_scan_config(struct options *o, const struct scan_config *sc)
{
	int i;

	config_from_stored(o, sc);

	/*
	 * A stored pattern that no longer parses must stop the run, for the
	 * same reason a bad one on the command line does: carrying on scans a
	 * wider tree than the job was set up for, and this is the *unattended*
	 * path, so nobody would see it. Reachable since 1.6.0 - fnmatch
	 * tolerated syntax the glob parser rejects.
	 */
	for (i = 0; i < sc->nexcludes; i++) {
		if (add_exclude_pattern(sc->excludes[i])) {
			eprintf("Error: stored --exclude pattern from a "
				"previous run is no longer valid; re-run with "
				"the paths and options to update it.\n");
			return 1;
		}
	}

	return 0;
}

/* An unmounted filesystem's mount point; an unreadable directory is not. */
static bool is_empty_dir(const char *path, const struct stat *st)
{
	GDir *d = S_ISDIR(st->st_mode) ? g_dir_open(path, 0, NULL) : NULL;
	bool empty = d && !g_dir_read_name(d);

	if (d)
		g_dir_close(d);
	return empty;
}

/*
 * Drop replayed roots that no longer exist (warn on each), compacting the
 * array in place. Returns the number that survive. Refusing to run when none
 * survive is the caller's job: scanning zero roots would let the stat-based
 * prune wipe the whole hashfile (e.g. an unmounted drive). For the same reason
 * `away` gets every dropped root, and each one left as an empty directory,
 * which stays in the scan.
 */
static int drop_missing_roots(struct scan_config *sc, int *dropped,
			      struct prune_keep *away)
{
	int i, live = 0;

	*dropped = 0;

	for (i = 0; i < sc->nroots; i++) {
		struct stat st;

		/* longpath-ok: a stored scan root, which scan_file() already
		 * required to fit PATH_MAX. */
		if (stat(sc->roots[i], &st) == 0) {
			if (is_empty_dir(sc->roots[i], &st))
				prune_keep_add(away, sc->roots[i], false);
			sc->roots[live++] = sc->roots[i];
		} else {
			declare_display_path(disp, sc->roots[i]);

			eprintf("Warning: stored path \"%s\" no longer exists, "
				"skipping.\n", disp);
			prune_keep_add(away, sc->roots[i], true);
			free(sc->roots[i]);
			(*dropped)++;
		}
	}
	/* Shrink the count to the compacted survivors; scan_config_free() then
	 * frees exactly those and nothing is double-freed or leaked. */
	sc->nroots = live;
	return live;
}

/*
 * A replay inherits -d from the run that seeded the hashfile, and the setup
 * flow makes that easy to get wrong: the docs walk the user through a first run
 * to establish the hashfile, and the man page actively suggests a preview run
 * *without* -d. Seed it that way and the timer inherits run_dedupe = 0 - after
 * which it walks the tree, updates hashes, records a run, exits 0 and reclaims
 * nothing, every week, indistinguishably from a healthy job. --history shows a
 * growing list of runs with 0 B reclaimed, which is also what a healthy job on
 * an already-deduped tree looks like.
 *
 * Not an error: a hash-only scheduled job is a legitimate setup (keeping a
 * hashfile warm so a later -d run is fast), so refusing would break working
 * configurations. Just say so, with the command that fixes it - the whole point
 * of a replay is that the user no longer remembers the arguments. On stderr, so
 * -q (what the shipped unit runs) still shows it.
 *
 * The command has to carry every stored setting, not only -r and the roots
 * (#285): it is a normal run, so it stores its own configuration, and one
 * without the stored excludes and size limits would from then on scan - and
 * deduplicate - exactly what the job was set up to skip. Every word is quoted
 * for the shell it gets pasted into, byte for byte. `sc` holds the roots that
 * are left: with a missing one in it, the command exits 2 and does not store it.
 * One that is an empty directory stays in the command, or it would be out of
 * the stored configuration for good. But the command names its paths, so it
 * prunes by existence, that root's rows included: hence the advice to wait.
 */
static void print_rerun_hint(const struct scan_config *sc, const char *hashfile,
			     int dropped, const struct prune_keep *away)
{
	struct scan_config with_d = *sc;
	_cleanup_(freep) char *opts = NULL;
	_cleanup_(freep) char *hf = shell_quote(hashfile);
	GString *cmd = g_string_new(NULL);
	int empty = 0;
	int i;

	for (i = 0; i < away->n; i++)
		empty += !away->roots[i].missing;
	with_d.run_dedupe = 1;
	opts = scan_config_options_str(&with_d);
	g_string_append_printf(cmd, "oans %s --hashfile=%s", opts, hf);
	for (i = 0; i < sc->nexcludes; i++) {
		_cleanup_(freep) char *q = shell_quote(sc->excludes[i]);

		g_string_append_printf(cmd, " --exclude=%s", q);
	}
	for (i = 0; i < sc->nroots; i++) {
		_cleanup_(freep) char *q = shell_quote(sc->roots[i]);

		g_string_append_printf(cmd, " %s", q);
	}

	declare_display_path(disp, hashfile);

	eprintf("WARNING: the stored configuration for %s has no -d, so "
		"this run will hash but not deduplicate.\n", disp);
	/* escape-ok: shell_quote() left no control byte in the command. */
	eprintf("         Re-run once with -d and the paths to update "
		"it:\n           %s\n", cmd->str);
	if (dropped)
		eprintf("         It leaves out %d stored path%s that no longer "
			"exist%s; to keep %s, wait until %s back.\n", dropped,
			dropped == 1 ? "" : "s", dropped == 1 ? "s" : "",
			dropped == 1 ? "it" : "them",
			dropped == 1 ? "it is" : "they are");
	if (empty)
		eprintf("         %d of its paths %s empty now. If that is a "
			"filesystem that is not mounted, wait until it is "
			"back, or its files are hashed again.\n", empty,
			empty == 1 ? "is" : "are");
	g_string_free(cmd, TRUE);
}

bool scan_config_is_stored(struct dbhandle *db)
{
	struct scan_config sc = {0};
	bool stored = dbfile_load_scan_config(db, &sc) > 0;

	scan_config_free(&sc);
	return stored;
}

/*
 * Persist this run's scan-shaping options, roots and user excludes so a later
 * bare `oans --hashfile=X` replays it. Roots are canonicalised (as the scan
 * itself does) so replay is independent of the working directory. Best-effort:
 * a failure only means the next run needs its arguments again.
 */
void persist_scan_config(const struct run_request *req,
			 struct dbhandle *db, char **roots, int nroots)
{
	struct scan_config sc = {0};
	char **abs = calloc(nroots, sizeof(*abs));
	int i;

	abort_on(!abs);
	for (i = 0; i < nroots; i++) {
		char buf[PATH_MAX];

		/* longpath-ok: a scan root; see scan_file() for the limit and
		 * the message a user gets when a root exceeds it. */
		if (realpath(roots[i], buf)) {
			abs[sc.nroots++] = strdup(buf);
			continue;
		}
		/*
		 * Say so rather than dropping it. This config is what a bare
		 * `oans --hashfile=X` replays, so an omitted root means a later
		 * scheduled run silently covers less ground than this one did --
		 * and the "all roots gone" guard never fires, because the root
		 * was never stored to go missing.
		 */
		declare_display_path(root, roots[i]);

		eprintf("Warning: not storing root \"%s\" in the hashfile: %s. "
			"A later replay of this hashfile will not cover it.\n",
			root, strerror(errno));
	}

	config_to_stored(&req->opts, &sc);
	sc.roots = abs;
	sc.excludes = req->excludes;
	sc.nexcludes = req->nexcludes;

	if (dbfile_store_scan_config(db, &sc))
		eprintf("Warning: could not store scan configuration in the "
			"hashfile.\n");

	for (i = 0; i < sc.nroots; i++)
		free(abs[i]);
	free(abs);
}

/*
 * A bare `oans --hashfile=X`: read the scan config (options + roots +
 * excludes) the last run stored into `replay`, apply its options to `o`, and
 * drop the roots that are gone (*dropped counts them, #146; `away` lists them
 * and the empty ones). Answers 1, having
 * said why, when there is nothing to replay or nothing left to scan; 0 with the
 * surviving roots in replay->roots.
 */
int replay_scan_config(struct dbhandle *db, struct options *o,
		       struct scan_config *replay, int *dropped,
		       struct prune_keep *away)
{
	int have = dbfile_load_scan_config(db, replay);
	int live;

	if (have < 0) {
		eprintf("Error: could not read the stored scan "
			"configuration; refusing to replay it.\n");
		return 1;
	}
	if (!have) {
		_cleanup_(freep) char *hf = shell_quote(o->hashfile);

		/* escape-ok: shell_quote() leaves no control byte. */
		eprintf("Error: no files given and the hashfile has no "
			"stored scan configuration to replay.\n"
			"Run once with the paths to record it, e.g.:\n"
			"  oans -dr --hashfile=%s <dir>...\n", hf);
		return 1;
	}

	if (apply_scan_config(o, replay))
		return 1;
	live = drop_missing_roots(replay, dropped, away);
	if (live == 0) {
		eprintf("Error: none of the stored paths exist; refusing "
			"to run (this would prune the whole hashfile).\n");
		return 1;
	}
	if (!replay->run_dedupe)
		print_rerun_hint(replay, o->hashfile, *dropped, away);
	qprintf("Replaying stored scan of %d path%s from the hashfile.\n",
		live, live == 1 ? "" : "s");
	return 0;
}
