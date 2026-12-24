/*
 * progress_json.c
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
 */

/*
 * --progress=json: newline-delimited records on stderr, read from the state
 * the printer hands in (progress_printer.c sets the cadence). The format is
 * documented in docs/man/oans.md.
 */
#include <inttypes.h>
#include <stdlib.h>

#include "util.h"
#include "progress.h"
#include "progress_int.h"

/* The live edge for the JSON stream: scanning and hashing overlap, so the
 * hashing tick begins once the listing is complete; dedupe once it starts. */
enum jphase progress_json_phase(const struct progress_state *ps)
{
	return ps->dd.phase ? JP_DEDUPE :
	       (ps->scan.listing_completed ? JP_HASH : JP_SCAN);
}

/*
 * One newline-delimited JSON progress object on stderr for the given phase.
 * Numbers are raw (bytes, file/group counts); *_sec fields are seconds. Fields
 * that are not yet measurable (ETA, rate) are simply omitted. Consumers read a
 * line at a time and can ignore any line that is not valid JSON (e.g. an
 * interleaved error). files_scanned/bytes_scanned are the per-run sums the
 * caller refreshed this tick. See docs/man/oans.md.
 */
void progress_json_emit(const struct progress_state *ps, enum jphase phase)
{
	double elapsed = elapsed_seconds();
	/*
	 * Built in memory and written once (#286): a record made of several
	 * fprintf()s on unbuffered stderr could have an eprintf() from a worker
	 * land between them, and the consumer then got two lines that do not
	 * parse.
	 */
	char *buf = NULL;
	size_t size = 0;
	FILE *out = open_memstream(&buf, &size);

	if (!out)
		return;

	switch (phase) {
	case JP_DEDUPE: {
		uint64_t done = ps->dd.done, queued = ps->dd.queued;
		uint64_t total = ps->dd.estimate > queued ? ps->dd.estimate : queued;
		uint64_t st = ps->search_total, sd = ps->search_processed;
		uint64_t wdone = ps->dd.work_done_bytes;
		uint64_t wtotal = progress_work_total_clamped(ps);
		double de = (g_get_monotonic_time() - ps->dd.start_us) / 1e6;
		/* Machine consumers get the byte-weighted ETA when available. */
		double eta = wtotal ? dedupe_eta_seconds(wdone, wtotal, de)
				    : dedupe_eta_seconds(done, total, de);

		/* Raw values (no monotone clamp): consumers want truth. */
		fprintf(out, "{\"phase\":\"dedupe\",\"elapsed_sec\":%.2f,"
			"\"groups\":%" PRIu64 ",\"groups_total\":%" PRIu64 ","
			"\"work_done_bytes\":%" PRIu64 ","
			"\"work_total_bytes\":%" PRIu64 ","
			"\"reclaimed_bytes\":%" PRIu64, elapsed, done, total,
			wdone, wtotal, (uint64_t)ps->dd.reclaimed);
		if (ps->dd.activity)
			fprintf(out, ",\"activity\":\"%s\"", ps->dd.activity);
		if (st)
			fprintf(out, ",\"search_files\":%" PRIu64 ","
				"\"search_files_total\":%" PRIu64, sd, st);
		if (eta > 0.0)
			fprintf(out, ",\"eta_sec\":%.1f", eta);
		break;
	}
	case JP_SCAN:
		fprintf(out, "{\"phase\":\"scanning\",\"elapsed_sec\":%.2f,"
			"\"files_examined\":%" PRIu64 ",\"files_to_hash\":%" PRIu64,
			elapsed, ps->scan.files_examined, ps->scan.total_files_count);
		break;
	case JP_HASH: {
		uint64_t tf = ps->scan.total_files_count, tb = ps->scan.total_bytes_count;

		fprintf(out, "{\"phase\":\"hashing\",\"elapsed_sec\":%.2f,"
			"\"files\":%" PRIu64 ",\"files_total\":%" PRIu64 ","
			"\"bytes\":%" PRIu64 ",\"bytes_total\":%" PRIu64,
			elapsed, ps->files_scanned, tf, ps->bytes_scanned, tb);
		if (ps->bytes_scanned && elapsed > 1.0) {
			double eta = scan_eta_seconds(ps->bytes_scanned, ps->files_scanned,
						      tb, tf, ps->eta_file_weight, elapsed);

			fprintf(out, ",\"bytes_per_sec\":%.0f",
				ps->bytes_scanned / elapsed);
			if (eta > 0.0)
				fprintf(out, ",\"eta_sec\":%.1f", eta);
		}
		break;
	}
	}
	fprintf(out, "}\n");
	fclose(out);
	fwrite(buf, 1, size, stderr);
	fflush(stderr);
	free(buf);
}

/* Emitted once at the end of a run when --progress=json is set. */
void progress_json_done(const struct progress_state *ps,
			uint64_t files_scanned, uint64_t groups,
			uint64_t reclaimed, int exit_status)
{
	if (!ps->json)
		return;
	fprintf(stderr, "{\"event\":\"done\",\"elapsed_sec\":%.2f,"
		"\"files_scanned\":%" PRIu64 ",\"groups_deduped\":%" PRIu64 ","
		"\"reclaimed_bytes\":%" PRIu64 ",\"exit_status\":%d}\n",
		elapsed_seconds(), files_scanned, groups, reclaimed,
		exit_status);
	fflush(stderr);
}
