/*
 * The dedupe phase's reads by generation window: the loaders of duplicate
 * extents and blocks hand their rows to a callback (dedupe_load.c builds the
 * model from them). And the work estimate behind the progress bar. Whole files
 * are dbfile_groups.c's.
 */

#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <sqlite3.h>

#include "debug.h"
#include "dbfile.h"
#include "dbfile_int.h"
#include "progress.h"

int dbfile_get_file_row(struct dbhandle *db, int64_t fileid,
			dbfile_file_row_fn fn, void *priv)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.load_filerec;
	struct dbfile_file_row row = { .fileid = fileid };

	ret = sqlite3_bind_int64(stmt, 1, fileid);
	if (ret) {
		perror_sqlite(ret, "binding fileid");
		return ret;
	}

	ret = sqlite3_step(stmt);
	if (ret == SQLITE_DONE) {
		dprintf("dbfile_get_file_row: no file found in hashdb: fileid = %lu\n", fileid);
		return 0;
	}

	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "executing statement");
		return ret;
	}

	row.filename = (const char *)sqlite3_column_text(stmt, 0);
	row.size = sqlite3_column_int64(stmt, 1);
	row.ino = sqlite3_column_int64(stmt, 2);
	row.flags = sqlite3_column_int(stmt, 3);

	return fn(&row, priv);
}

int dbfile_each_dupe_block(struct dbhandle *db, unsigned int seq_lo,
			   unsigned int seq_hi, dbfile_block_row_fn fn,
			   void *priv)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.get_duplicate_blocks;
	struct dbfile_block_row row;

	ret = sqlite3_bind_int64(stmt, 1, seq_lo);
	if (!ret)
		ret = sqlite3_bind_int64(stmt, 2, seq_hi);
	if (ret) {
		perror_sqlite(ret, "binding value");
		return ret;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		row.digest = sqlite3_column_blob(stmt, 0);
		row.fileid = sqlite3_column_int64(stmt, 1);
		row.loff = sqlite3_column_int64(stmt, 2);

		ret = fn(&row, priv);
		if (ret)
			return ret;
	}
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "looking up hash");
		return ret;
	}

	return 0;
}

int dbfile_each_dupe_extent(struct dbhandle *db, unsigned int seq_lo,
			    unsigned int seq_hi, dbfile_extent_row_fn fn,
			    void *priv)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.get_duplicate_extents;
	struct dbfile_extent_row row;

	ret = sqlite3_bind_int64(stmt, 1, seq_lo);
	if (!ret)
		ret = sqlite3_bind_int64(stmt, 2, seq_hi);
	if (ret) {
		perror_sqlite(ret, "binding value");
		return ret;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		row.digest = sqlite3_column_blob(stmt, 0);
		row.fileid = sqlite3_column_int64(stmt, 1);
		row.loff = sqlite3_column_int64(stmt, 2);
		row.len = sqlite3_column_int64(stmt, 3);
		row.poff = sqlite3_column_int64(stmt, 4);

		ret = fn(&row, priv);
		if (ret)
			return ret;
	}
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "looking up hash");
		return ret;
	}

	return 0;
}

int dbfile_load_nondupe_file_extents(struct dbhandle *db, int64_t fileid,
				     unsigned int seq_lo,
				     struct file_extent **ret_extents,
				     unsigned int *num_extents)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.get_nondupe_extents;
	uint64_t count = 0, capacity = 0;
	struct file_extent *extents = NULL;

	ret = sqlite3_bind_int64(stmt, 1, fileid);
	if (!ret)
		ret = sqlite3_bind_int64(stmt, 2, seq_lo);
	if (ret) {
		perror_sqlite(ret, "binding values");
		goto out;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (count == capacity) {
			struct file_extent *tmp;

			/* Grow geometrically to avoid O(n^2) copying. */
			capacity = capacity ? capacity * 2 : 16;
			tmp = realloc(extents, capacity * sizeof(struct file_extent));
			if (!tmp) {
				ret = ENOMEM;
				goto out;
			}
			extents = tmp;
		}

		extents[count].loff = sqlite3_column_int64(stmt, 0);
		extents[count].len = sqlite3_column_int64(stmt, 1);
		extents[count].poff = sqlite3_column_int64(stmt, 2);

		count++;
	}

	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "stepping nondupe extents statement");
		goto out;
	}
	ret = 0;
out:
	/*
	 * Publish only what survives. Assigning the out-parameters before the
	 * free would hand a failing caller a pointer to freed memory, and a
	 * partial count beside it - and the count is the more dangerous half,
	 * since a caller that trusts it over the return value reads freed
	 * memory of a plausible length. Clearing both is what makes "this
	 * returned an error" and "there is nothing here" the same state.
	 */
	if (ret) {
		free(extents);
		extents = NULL;
		count = 0;
	}
	*ret_extents = extents;
	*num_extents = count;
	return ret;
}

int dbfile_max_dedupe_seq(struct dbhandle *db, unsigned int *max)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.get_max_dedupe_seq;
	int ret = sqlite3_step(stmt);

	*max = 0;
	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "looking up the highest dedupe generation");
		return ret;
	}
	*max = sqlite3_column_int64(stmt, 0);
	return 0;
}

int dbfile_next_dedupe_seq(struct dbhandle *db, unsigned int seq,
			   unsigned int *next)
{
	char sql[80];
	int64_t v;
	int ret;

	snprintf(sql, sizeof(sql),
		 "select min(dedupe_seq) from files where dedupe_seq > %u;",
		 seq);
	ret = dbfile_query_i64(db->db, sql, &v);
	if (ret)
		perror_sqlite(ret, "looking up the next dedupe generation");
	*next = v;
	return ret;
}

/*
 * The two queries of dbfile_count_dupe_work(): how many duplicate groups this
 * dedupe phase touches, and how many bytes it will byte-compare.
 *
 * Same shape as the pass loaders (#265): group only this run's new rows
 * (dedupe_seq > ?1) through the sorter, and ask once per group whether it has
 * an older member, through the digest index (#270). Before, a group was
 * admitted by an IN (...) set of the new rows, which SQLite fills in random
 * key order and so rewrites about one temp page per row (#260) - gigabytes
 * when much of the hashfile is new - and the extent query ran FILEDUP_MEMBER
 * once per extent row instead of once per file.
 *
 * Each group yields its work as w, or NULL when it is no group: count(w) and
 * sum(w) then skip it, with no WHERE for SQLite to push back into the grouping
 * and evaluate the probe a second time. The work mirrors the loaders: with an
 * older member, every new one is deduped against it (new copies); without,
 * one new member becomes the target (new copies - 1), and a single new member
 * with no older one is no group at all.
 *
 * Two forms of each, chosen by the caller:
 *
 *   *_SINCE (seq_lo > 0) reads only the new rows, through idx_files_dedupeseq.
 *   The files query groups by `+f.digest` for that: with the bare column,
 *   SQLite reads the whole (digest, size) index in group order to save a sort,
 *   which on 2M files took 3 s for one new generation instead of 0.
 *
 *   *_ALL (seq_lo == 0, a first scan or a run without --hashfile) has no
 *   window, since every generation is at least 1, and no older member to ask
 *   for. The files query then reads the (digest, size) index in order. `?1 > 0`
 *   stands in for the probe: it is false here, and it keeps ?1 in the
 *   statement for the caller to bind.
 *
 * The extent query takes the window's files first (cross join) and reads
 * their extents by fileid, so FILEDUP_MEMBER runs once per file.
 */
#define FILES_OLD_MEMBERS						\
"(select count(*) from files o "					\
"	where o.digest = f.digest and o.size = f.size "			\
"	and o.dedupe_seq <= ?1 and not (o.flags & 1))"

/*
 * Whether the group's target is new this run. If so, the run also moves the
 * o older copies onto it (#272), so the group is c - 1 + o copies instead of c.
 */
#define FILES_TARGET_IS_NEW	FILES_ELECTED("dedupe_seq > ?1", "g")

#define EXTENTS_OLD_MEMBER						\
"exists (select 1 " EXTENTS_OLDER_COPY("e") ")"

/*
 * The sum of the groups' work, `w`, each cut as dext_work() cuts it. total(),
 * a double (exact to 2^53), because sum() fails the query on overflow.
 */
#define SUM_OF_WORK							\
"cast(total(min(w, " G_STRINGIFY(PDEDUPE_GROUP_WORK_MAX) ")) as integer)"

#define COUNT_FILES_WORK(OLD, WINDOW, KEY)				\
"select count(w), " SUM_OF_WORK " from ( "				\
"  select case when o > 0 then size * (c + "				\
"                  case when " FILES_TARGET_IS_NEW " then o - 1 else 0 end) " \
"              when c > 1 then size * (c - 1) end as w "		\
"  from ( "								\
"    select f.digest as digest, f.size as size, count(*) as c, "	\
"           " OLD " as o "						\
"    from files f "							\
"    where f.digest is not null and not (f.flags & 1) " WINDOW		\
"    group by " KEY ", f.size) g)"

/*
 * The same for the rest of an unfinished pass: the groups behind the key
 * (?3, ?4), for the generations (?1, ?2]. The target can be a file above them,
 * which is not moved here but has all others moved onto it, the older ones
 * too. A group whose only new member is its target, with no older one, is none.
 *
 * One form for every seq_lo: in the order of the index it was as slow, since the
 * lookups per group are the cost (2M files all left: 5.3 s, once in the run
 * after an interrupt, and 2.5 s for *_ALL, which has none for a lone file).
 */
#define COUNT_FILES_REST						\
"select count(w), " SUM_OF_WORK " from ( "				\
"  select nullif(size * (c + case when " FILES_TARGET_IS_NEW		\
"      then o - " FILES_ELECTED("dedupe_seq <= ?2", "g")		\
"      else 0 end), 0) as w "						\
"  from ( "								\
"    select f.digest as digest, f.size as size, count(*) as c, "	\
"           " FILES_OLD_MEMBERS " as o "				\
"    from files f "							\
"    where f.digest is not null and not (f.flags & 1) "			\
"    and f.dedupe_seq > ?1 and f.dedupe_seq <= ?2 "			\
"    and (+f.digest, f.size) > (?3, ?4) "				\
"    group by +f.digest, f.size) g)"

#define COUNT_EXTENTS_WORK(OLD, WINDOW)					\
"select count(w), " SUM_OF_WORK " from ( "				\
"  select case when " OLD " then e.len * count(*) "			\
"              when count(*) > 1 then e.len * (count(*) - 1) end as w "	\
"  from files f cross join extents e on e.fileid = f.id "		\
"  where not " EXTENTS_LEFT_OUT("f") WINDOW				\
"  group by e.digest, e.len)"

#define COUNT_FILES_WORK_SINCE						\
	COUNT_FILES_WORK(FILES_OLD_MEMBERS, "and f.dedupe_seq > ?1 ", "+f.digest")
#define COUNT_FILES_WORK_ALL						\
	COUNT_FILES_WORK("(?1 > 0)", "", "f.digest")
#define COUNT_EXTENTS_WORK_SINCE					\
	COUNT_EXTENTS_WORK(EXTENTS_OLD_MEMBER, "and f.dedupe_seq > ?1 ")
#define COUNT_EXTENTS_WORK_ALL						\
	COUNT_EXTENTS_WORK("?1 > 0", "")

/*
 * Run `sql` with seq_lo bound to ?1, and what it asks of `rest` to the others,
 * and add the first two columns to *a and *b.
 */
static void add_2u64(sqlite3 *db, const char *sql, unsigned int seq_lo,
		     const struct dbfile_unfinished *rest,
		     uint64_t *a, uint64_t *b)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret;

	ret = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
	if (ret == SQLITE_OK)
		ret = sqlite3_bind_int64(stmt, 1, seq_lo);
	if (ret == SQLITE_OK && rest) {
		sqlite3_bind_int64(stmt, 2, rest->hi);
		sqlite3_bind_blob(stmt, 3, rest->last.digest,
				  sizeof(rest->last.digest), SQLITE_STATIC);
		ret = sqlite3_bind_int64(stmt, 4, (int64_t)rest->last.size);
	}
	if (ret == SQLITE_OK)
		ret = sqlite3_step(stmt);
	if (ret != SQLITE_ROW) {
		/* Only the progress total is lost, so the run goes on. */
		perror_sqlite(ret, "estimating the dedupe work");
		return;
	}
	*a += sqlite3_column_int64(stmt, 0);
	*b += sqlite3_column_int64(stmt, 1);
}

/*
 * How much the dedupe phase is about to do, for the progress bar: the number of
 * duplicate groups and the exact kernel byte-verify volume, both counting only
 * generations above where each pass starts. Pure display - nothing here decides
 * what gets deduplicated.
 *
 * One query per pass yields both figures, rather than one per figure: they group
 * over the identical row set, so counting and summing separately scanned it
 * twice (measured 5.10 s vs 10.00 s at 100% new) and left two copies of a
 * predicate that must not drift.
 */
void dbfile_count_dupe_work(struct dbhandle *db, unsigned int files_lo,
			    const struct dbfile_unfinished *unfinished,
			    unsigned int extents_lo, bool whole_file_only,
			    uint64_t *groups, uint64_t *bytes)
{
	uint64_t fgroups = 0, fbytes = 0, egroups = 0, ebytes = 0;

	/* An unfinished pass is two, each of its own bounds. */
	if (unfinished && unfinished->hi) {
		add_2u64(db->db, COUNT_FILES_REST, files_lo, unfinished,
			 &fgroups, &fbytes);
		files_lo = unfinished->hi;
	}

	/*
	 * Whole-file work: a group with an older member counts all its new
	 * members, and a group with only new members counts all but one (see
	 * COUNT_FILES_WORK). Summing per group does not depend on how the
	 * generations are split into passes: across passes the first new member
	 * becomes the older member of the later ones. A group whose elected
	 * target is new this run counts its older members too, as the loader
	 * moves them onto it (FILES_TARGET_IS_NEW, #272).
	 */
	add_2u64(db->db, files_lo ?
		 COUNT_FILES_WORK_SINCE : COUNT_FILES_WORK_ALL,
		 files_lo, NULL, &fgroups, &fbytes);

	/*
	 * Extent work, excluding extents whose file is a whole-file dup-group
	 * member: GET_DUPLICATE_EXTENTS excludes them, since the whole-file pass
	 * sees to such a file, so counting them would double-count. The group
	 * count gets the exclusion for free by sharing this query - it used to
	 * over-count them (400k vs 200k groups on a 2M-extent hashfile).
	 */
	if (!whole_file_only)
		add_2u64(db->db, extents_lo ?
			 COUNT_EXTENTS_WORK_SINCE : COUNT_EXTENTS_WORK_ALL,
			 extents_lo, NULL, &egroups, &ebytes);

	/*
	 * The whole-file and extent groups overlap heavily (a duplicate file is
	 * also a set of duplicate extents), so summing the counts overshoots.
	 * The larger of the two is a closer, under-biased estimate for the bar;
	 * the caller clamps it up if the running count exceeds it. The *bytes*
	 * do sum: the exclusion above makes the two disjoint.
	 */
	*groups = fgroups > egroups ? fgroups : egroups;
	*bytes = fbytes + ebytes;
}
