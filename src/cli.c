/*
 * cli.c - the command line, and the run's configuration it starts.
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

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "csum.h"
#include "debug.h"
#include "exclude.h"
#include "progress.h"
#include "storage.h"
#include "util.h"

#include "cli.h"
#include "hashfile_admin.h"

/* What a run does unless the command line or a replay says otherwise. */
static const struct options options_defaults = {
	.run_dedupe = 0,
	.recurse_dirs = false,
	/* Thread counts: 0 == auto, resolved in apply_storage_defaults(). */
	.io_threads = 0,
	.walk_threads = 0,
	.hash_threads = 0,
	.dedupe_threads = 0,
	.search_threads = 0,
	.skip_zeroes = false,
	.skip_readonly_subvols = false,
	.only_whole_files = false,
	.do_block_hash = false,
	.dedupe_same_file = true,
	.batch_size = 1024,
	.min_filesize = 1,	/* default: only skip empty files */
	.max_filesize = 0,	/* default: no upper bound */
};

/* adapted from ocfs2-tools */
static int parse_dedupe_opts(const char *raw_opts, struct options *o)
{
	_cleanup_(freep) char *opts;
	char *token, *next, *p, *arg;
	int print_usage = false;
	int invert, ret = 0;

	opts = strdup(raw_opts);

	for (token = opts; token && *token; token = next) {
		p = strchr(token, ',');
		next = NULL;
		invert = 0;

		if (p) {
			*p = '\0';
			next = p + 1;
		}

		arg = strstr(token, "no");
		if (arg == token) {
			invert = 1;
			token += strlen("no");
		}

		if (strcmp(token, "same") == 0) {
			o->dedupe_same_file = !invert;
		} else if (strcmp(token, "partial") == 0) {
			o->do_block_hash = !invert;
		} else if (strcmp(token, "only_whole_files") == 0) {
			o->only_whole_files = !invert;
		} else {
			print_usage = true;
			break;
		}
	}

	if (print_usage) {
		eprintf("Bad dedupe options specified. Valid dedupe "
			"options are:\n"
			"\t[no]same\n"
			"\t[no]only_whole_files\n"
			"\t[no]partial\n");
		ret = EINVAL;
	}

	return ret;
}

enum {
	DEBUG_OPTION = CHAR_MAX + 1,
	HELP_OPTION,
	VERSION_OPTION,
	HASHFILE_OPTION,
	IO_THREADS_OPTION,
	WALK_THREADS_OPTION,
	HASH_THREADS_OPTION,
	DEDUPE_THREADS_OPTION,
	SEARCH_THREADS_OPTION,
	CPU_THREADS_OPTION,
	SKIP_ZEROES_OPTION,
	SKIP_RO_SUBVOLS_OPTION,
	NO_SKIP_RO_SUBVOLS_OPTION,
	DEDUPE_OPTS_OPTION,
	QUIET_OPTION,
	EXCLUDE_OPTION,
	BATCH_SIZE_OPTION,
	NO_COLOR_OPTION,
	MIN_FILESIZE_OPTION,
	MAX_FILESIZE_OPTION,
	STATS_OPTION,
	PRUNE_BLOCKS_OPTION,
	HISTORY_OPTION,
	JSON_OPTION,
	PROGRESS_OPTION,
	PRIORITY_OPTION,
};

/* One-line synopsis, printed on a usage error (e.g. run with no arguments). */
static void usage(void)
{
	eprintf("Usage: oans [options] <file|dir>...\n"
		"Try 'oans --help' for more information.\n");
}

/*
 * A whole number in [1, max] for option `opt`, or an error (#284). strtoul()
 * alone took `8x` as 8 and `-1` as 4294967295 threads, which then tripped an
 * abort_on() in the scan.
 */
static int parse_count(const char *opt, const char *arg, unsigned long max,
		       unsigned int *out)
{
	char *end;
	unsigned long v;

	errno = 0;
	v = strtoul(arg, &end, 10);
	if (!isdigit((unsigned char)arg[0]) || *end || errno || v < 1 ||
	    v > max) {
		eprintf("Error: %s takes a whole number from 1 to %lu, "
			"\"%s\" found\n", opt, max, arg);
		return -1;
	}
	*out = (unsigned int)v;
	return 0;
}

/* A size option into *out, or an error when it is not in [1, max]. */
static int parse_size_opt(const char *opt, const char *arg, uint64_t max,
			  uint64_t *out)
{
	if (parse_size(arg, out))
		return -1;
	if (*out < 1 || *out > max) {
		eprintf("Error: %s must be from 1 to %" PRIu64 ", \"%s\" "
			"found\n", opt, max, arg);
		return -1;
	}
	return 0;
}

#define MAX_THREADS	1024

enum cli_status cli_parse(int argc, char **argv, struct run_request *req)
{
	struct options *o = &req->opts;
	unsigned int list_only_opt = 0, rm_only_opt = 0, stats_only_opt = 0;
	unsigned int history_only_opt = 0, json_only_opt = 0;
	unsigned int prune_blocks_opt = 0;
	int c, numfiles;

	static const struct option long_ops[] = {
		{ "debug", 0, NULL, DEBUG_OPTION },
		{ "help", 0, NULL, HELP_OPTION },
		{ "version", 0, NULL, VERSION_OPTION },
		{ "hashfile", 1, NULL, HASHFILE_OPTION },
		{ "io-threads", 1, NULL, IO_THREADS_OPTION },
		{ "walk-threads", 1, NULL, WALK_THREADS_OPTION },
		{ "hash-threads", 1, NULL, HASH_THREADS_OPTION },
		{ "dedupe-threads", 1, NULL, DEDUPE_THREADS_OPTION },
		{ "search-threads", 1, NULL, SEARCH_THREADS_OPTION },
		{ "cpu-threads", 1, NULL, CPU_THREADS_OPTION },	/* old name */
		{ "skip-zeroes", 0, NULL, SKIP_ZEROES_OPTION },
		{ "skip-readonly-subvols", 0, NULL, SKIP_RO_SUBVOLS_OPTION },
		{ "no-skip-readonly-subvols", 0, NULL, NO_SKIP_RO_SUBVOLS_OPTION },
		{ "dedupe-options", 1, NULL, DEDUPE_OPTS_OPTION },
		{ "quiet", 0, NULL, QUIET_OPTION },
		{ "exclude", 1, NULL, EXCLUDE_OPTION },
		{ "batchsize", 1, NULL, BATCH_SIZE_OPTION },
		{ "no-color", 0, NULL, NO_COLOR_OPTION },
		{ "min-filesize", 1, NULL, MIN_FILESIZE_OPTION },
		{ "max-filesize", 1, NULL, MAX_FILESIZE_OPTION },
		{ "stats", 0, NULL, STATS_OPTION },
		{ "prune-block-hashes", 0, NULL, PRUNE_BLOCKS_OPTION },
		{ "history", 0, NULL, HISTORY_OPTION },
		{ "json", 0, NULL, JSON_OPTION },
		{ "progress", 1, NULL, PROGRESS_OPTION },
		{ "priority", 1, NULL, PRIORITY_OPTION },
		{ NULL, 0, NULL, 0}
	};

	*o = options_defaults;
	/*
	 * The environment, read here and in test_hooks.c only (`make
	 * lint-arch`). NO_COLOR (no-color.org) is --no-color, which may still
	 * turn it on below; set to anything, even empty, it counts.
	 */
	req->no_color = getenv("NO_COLOR") != NULL;
	o->scan_stats = getenv("DUPEREMOVE_SCAN_STATS") != NULL;
	o->no_layout_copy = getenv("DUPEREMOVE_NO_LAYOUT_COPY") != NULL;
	if (argc < 2) {
		usage();
		return CLI_EXIT_FAILURE;
	}

	/* Start over: the unit tests parse many command lines in one process. */
	optind = 0;

	while ((c = getopt_long(argc, argv, "b:vdrhLRqB:m:", long_ops, NULL))
	       != -1) {
		switch (c) {
		case 'b': {
			uint64_t bs;

			/* Checked before narrowing: 2^32 + 4K used to pass as
			 * 4K (#284). */
			if (parse_size(optarg, &bs))
				return CLI_EXIT_FAILURE;
			/* A multiple of 4K, the smallest filesystem block: a
			 * block that ends inside one can never be shared whole
			 * (5000 used to be accepted). A power of two is not
			 * needed; fill_buffer() keeps the block grid. */
			if (bs < MIN_BLOCKSIZE || bs > MAX_BLOCKSIZE ||
			    bs % MIN_BLOCKSIZE) {
				eprintf("Error: Blocksize must be a multiple of "
					"%uK from %uK to %uM, %s found\n",
					MIN_BLOCKSIZE / 1024, MIN_BLOCKSIZE / 1024,
					MAX_BLOCKSIZE / (1024 * 1024), optarg);
				return CLI_EXIT_FAILURE;
			}
			blocksize = (unsigned int)bs;
			o->blocksize_given = true;
			break;
		}
		case 'd':
			o->run_dedupe = 1;
			break;
		case 'r':
			o->recurse_dirs = true;
			break;
		case VERSION_OPTION:
			return CLI_VERSION;
		case DEBUG_OPTION:
			debug = 1;
			verbose = 1;
			break;
		case 'v':
			verbose = 1;
			break;
		case 'h':
			return CLI_HELP;
		case HASHFILE_OPTION:
			/* SQLite takes "" for a private temporary database: the
			 * run stored nothing and found no duplicates. */
			if (!*optarg) {
				eprintf("Error: --hashfile needs a file name\n");
				return CLI_EXIT_FAILURE;
			}
			free(o->hashfile);
			o->hashfile = strdup(optarg);
			break;
		case IO_THREADS_OPTION:
			if (parse_count("--io-threads", optarg, MAX_THREADS,
					&o->io_threads))
				return CLI_EXIT_FAILURE;
			break;
		case WALK_THREADS_OPTION:
			if (parse_count("--walk-threads", optarg, MAX_THREADS,
					&o->walk_threads))
				return CLI_EXIT_FAILURE;
			break;
		case HASH_THREADS_OPTION:
			if (parse_count("--hash-threads", optarg, MAX_THREADS,
					&o->hash_threads))
				return CLI_EXIT_FAILURE;
			break;
		case DEDUPE_THREADS_OPTION:
			if (parse_count("--dedupe-threads", optarg, MAX_THREADS,
					&o->dedupe_threads))
				return CLI_EXIT_FAILURE;
			break;
		case SEARCH_THREADS_OPTION:
			if (parse_count("--search-threads", optarg, MAX_THREADS,
					&o->search_threads))
				return CLI_EXIT_FAILURE;
			break;
		case CPU_THREADS_OPTION:	/* the old name, same field */
			if (parse_count("--cpu-threads", optarg, MAX_THREADS,
					&o->search_threads))
				return CLI_EXIT_FAILURE;
			break;
		case SKIP_ZEROES_OPTION:
			o->skip_zeroes = true;
			break;
		case SKIP_RO_SUBVOLS_OPTION:
			o->skip_readonly_subvols = true;
			break;
		case NO_SKIP_RO_SUBVOLS_OPTION:
			o->skip_readonly_subvols = false;
			break;
		case DEDUPE_OPTS_OPTION:
			if (parse_dedupe_opts(optarg, o))
				return CLI_EXIT_FAILURE;
			break;
		case 'L':
			list_only_opt = 1;
			break;
		case 'R':
			rm_only_opt = 1;
			break;
		case PRUNE_BLOCKS_OPTION:
			prune_blocks_opt = 1;
			break;
		case STATS_OPTION:
			stats_only_opt = 1;
			break;
		case HISTORY_OPTION:
			history_only_opt = 1;
			break;
		case JSON_OPTION:
			json_only_opt = 1;
			break;
		case PROGRESS_OPTION:
			if (strcmp(optarg, "json") != 0) {
				eprintf("Error: --progress only supports 'json', "
					"'%s' found\n", optarg);
				return CLI_EXIT_FAILURE;
			}
			o->progress_json = true;
			break;
		case PRIORITY_OPTION:
			if (strcmp(optarg, "low") == 0) {
				req->normal_priority = false;
			} else if (strcmp(optarg, "normal") == 0) {
				req->normal_priority = true;
			} else {
				eprintf("Error: --priority takes 'low' or "
					"'normal', '%s' found\n", optarg);
				return CLI_EXIT_FAILURE;
			}
			break;
		case QUIET_OPTION:
		case 'q':
			quiet = 1;
			break;
		case NO_COLOR_OPTION:
			req->no_color = true;
			break;
		case MIN_FILESIZE_OPTION:
		case 'm':
			if (parse_size_opt("--min-filesize", optarg, UINT64_MAX,
					   &o->min_filesize))
				return CLI_EXIT_FAILURE;
			break;
		case MAX_FILESIZE_OPTION:
			if (parse_size_opt("--max-filesize", optarg, UINT64_MAX,
					   &o->max_filesize))
				return CLI_EXIT_FAILURE;
			break;
		case EXCLUDE_OPTION:
			/*
			 * A rejected pattern is a typo in the command line, and
			 * carrying on would scan a wider tree than asked for -
			 * silently, since the run would still exit 0.
			 * add_exclude_pattern() has already said what is wrong.
			 */
			if (add_exclude_pattern(optarg))
				return CLI_EXIT_FAILURE;
			req->excludes = realloc(req->excludes,
				(req->nexcludes + 1) * sizeof(*req->excludes));
			abort_on(!req->excludes);
			req->excludes[req->nexcludes++] = strdup(optarg);
			break;
		case BATCH_SIZE_OPTION:
		case 'B': {
			uint64_t n;

			/* 0, or anything that narrowed to 0 like 4G, divided by
			 * zero after the scan (#284). */
			if (parse_size_opt("-B", optarg, 1ULL << 31, &n))
				return CLI_EXIT_FAILURE;
			o->batch_size = (unsigned int)n;
			break;
		}
		case HELP_OPTION:
			return CLI_HELP;
		case '?':
		default:
			/* getopt named the bad option; say where to look. */
			usage();
			return CLI_EXIT_FAILURE;
		}
	}

	numfiles = argc - optind;

	if (o->only_whole_files && o->do_block_hash) {
		eprintf("Error: using both only_whole_files and partial "
			"options have no meaning\n");
		return CLI_EXIT_FAILURE;
	}

	/*
	 * Always add the hashfile and its wal etc to the exclude list
	 * A wildcard would be easier but may exclude extra files silently,
	 * this would be confusing for the user.
	 */
	if (o->hashfile != NULL) {
		_cleanup_(freep) char *abs = absolute_path(o->hashfile);
		char tmp[PATH_MAX + 10] = {0,};

		add_exclude_path(abs);
		snprintf(tmp, PATH_MAX + 9, "%s-wal", abs);
		add_exclude_path(tmp);
		snprintf(tmp, PATH_MAX + 9, "%s-shm", abs);
		add_exclude_path(tmp);
	}

	req->files = &argv[optind];
	req->nfiles = numfiles;
	if (numfiles == 1 && strcmp(argv[optind], "-") == 0)
		req->stdin_list = true;

	if (o->max_filesize && o->max_filesize < o->min_filesize) {
		eprintf("Error: --max-filesize (%"PRIu64") is below "
			"--min-filesize (%"PRIu64"); no file could be "
			"scanned.\n", o->max_filesize, o->min_filesize);
		return CLI_EXIT_FAILURE;
	}

	/* -L/-R/--stats/--history/--json are mutually exclusive report modes. */
	unsigned int report_count = list_only_opt + rm_only_opt + stats_only_opt
				  + history_only_opt + json_only_opt
				  + prune_blocks_opt;
	/* Every report mode but -R takes no file list. */
	bool nofile_report = report_count && !rm_only_opt;

	if (report_count > 1) {
		eprintf("Error: use only one of '-L', '-R', '--stats', "
			"'--history', '--json', '--prune-block-hashes'.\n");
		return CLI_EXIT_FAILURE;
	}

	if (report_count) {
		if (!o->hashfile) {
			eprintf("Error: --hashfile= option is required with "
				"'-L', '-R', '--stats', '--history', '--json' "
				"or '--prune-block-hashes'.\n");
			return CLI_EXIT_FAILURE;
		}
		if (rm_only_opt && !numfiles) {
			eprintf("Error: -R takes the paths to remove, or '-' "
				"to read them from standard input\n");
			return CLI_EXIT_FAILURE;
		}
		if (nofile_report && numfiles) {
			eprintf("Error: -L/--stats/--history/--json/"
				"--prune-block-hashes do not take a file list "
				"argument\n");
			return CLI_EXIT_FAILURE;
		}
	}

	/*
	 * A bare `oans --hashfile=X` (no files) is allowed: main() replays the
	 * scan config stored in the hashfile. Without a hashfile there is nothing
	 * to replay, so a file list is still required.
	 */
	if (!nofile_report && numfiles == 0 && !o->hashfile) {
		eprintf("Error: a file list argument is required.\n");
		return CLI_EXIT_FAILURE;
	}

	/*
	 * Asked before anything is opened: SQLite puts /dev/null on a closed
	 * descriptor 0, and the list would then read as empty.
	 */
	if (req->stdin_list && fcntl(STDIN_FILENO, F_GETFD) == -1) {
		stdin_unreadable(errno);
		return CLI_EXIT_FAILURE;
	}

	req->mode = list_only_opt ? RUN_LIST :
		    rm_only_opt ? RUN_REMOVE :
		    stats_only_opt ? RUN_STATS :
		    history_only_opt ? RUN_HISTORY :
		    json_only_opt ? RUN_JSON :
		    prune_blocks_opt ? RUN_PRUNE_BLOCKS : RUN_SCAN;
	return CLI_RUN;
}

void run_request_free(struct run_request *req)
{
	int i;

	free(req->opts.hashfile);
	req->opts.hashfile = NULL;
	for (i = 0; i < req->nexcludes; i++)
		free(req->excludes[i]);
	free(req->excludes);
	req->excludes = NULL;
	req->nexcludes = 0;
}

/* A pool's own option, else the --io-threads shorthand, else `pick`. */
static unsigned int pool_threads(unsigned int own, unsigned int shorthand,
				 unsigned int pick)
{
	if (own)
		return own;
	return shorthand ? shorthand : pick;
}

/*
 * The thread counts for a storage profile, one per pool. A pool's own option
 * (--walk-threads, --hash-threads, --dedupe-threads, --search-threads) wins
 * over the --io-threads shorthand for the three I/O pools whatever their order
 * on the command line, since both are only read here. A pool with neither gets
 * the storage's pick: the dedupe pool the io-threads recommendation; the
 * walkers and the csum pool their own, larger on known non-rotational storage
 * and the io-threads answer elsewhere; the partial-mode search pool the core
 * count, capped. A zeroed profile (failed detect) reads as unknown media,
 * which every recommendation handles.
 */
static void resolve_thread_defaults(struct options *o,
				    const struct storage_profile *p,
				    unsigned int ncpus)
{
	unsigned int io = storage_recommend_io_threads(p, ncpus);
	unsigned int search = ncpus < AUTO_THREADS_CAP ? ncpus : AUTO_THREADS_CAP;

	o->walk_threads = pool_threads(o->walk_threads, o->io_threads,
				       storage_recommend_walk_threads(p, ncpus));
	o->hash_threads = pool_threads(o->hash_threads, o->io_threads,
				       storage_recommend_hash_threads(p, ncpus));
	o->dedupe_threads = pool_threads(o->dedupe_threads, o->io_threads, io);
	o->search_threads = pool_threads(o->search_threads, 0,
					 search ? search : 1);
}

/*
 * Apply the storage-derived defaults from the backing storage of the first scan
 * target: the scan-ETA rotational weight, and every thread count no option
 * set. Spinning disks are seek-bound and want fewer concurrent readers than
 * SSDs; a multi-device btrfs pool scales with its spindle count. One
 * storage_detect() serves both, so the weight is set before the thread counts.
 */
void apply_storage_defaults(struct options *o, const char *root)
{
	struct storage_profile p = {0};

	/*
	 * Detect the backing storage once: it sizes the thread defaults and
	 * the scan-ETA per-file weight. The weight must be set even when every
	 * thread count is fixed by a flag, so a NAS/HDD still gets the
	 * rotational weight.
	 */
	if (root)
		storage_detect(root, &p);
	pscan_set_storage_rotational(p.rotational && p.rotational_known);

	resolve_thread_defaults(o, &p, get_num_cpus());

	if (verbose) {
		char desc[96];

		storage_describe(&p, desc, sizeof(desc));
		vprintf("Storage: %s; threads: walk %u, hash %u, dedupe %u, "
			"search %u\n", desc, o->walk_threads, o->hash_threads,
			o->dedupe_threads, o->search_threads);
	}
}

/*
 * Built in scan_files(), right before filescan_init(), as the scan used to
 * read the options there: blocksize is the one -b set.
 */
struct filescan_params config_scan_params(const struct options *cfg)
{
	return (struct filescan_params){
		.hashfile = cfg->hashfile,
		.min_filesize = cfg->min_filesize,
		.max_filesize = cfg->max_filesize,
		.walk_threads = cfg->walk_threads,
		.hash_threads = cfg->hash_threads,
		.batch_size = cfg->batch_size,
		.recurse = cfg->recurse_dirs,
		.skip_readonly_subvols = cfg->skip_readonly_subvols,
		.keep_cached = cfg->run_dedupe,
		.layout_copy = !cfg->no_layout_copy,
		.stats = cfg->scan_stats,
		.hash = {
			.blocksize = blocksize,
			.block_hashes = cfg->do_block_hash,
			.skip_zeroes = cfg->skip_zeroes,
			.extent_hashes = !cfg->only_whole_files,
		},
	};
}

struct search_params config_search_params(const struct options *cfg)
{
	return (struct search_params){
		.nthreads = cfg->search_threads,
		.same_file = cfg->dedupe_same_file,
		.hashfile = cfg->hashfile,
	};
}
