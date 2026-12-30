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
 *   is false here: in place of the extents' probe, which also keeps ?1 in the
 *   statement for the caller to bind, and in the files' one, where it costs
 *   nothing.
 *
 * The extent query takes the window's files first (cross join) and reads
 * their extents by fileid, so FILEDUP_MEMBER runs once per file.
 */
/*
 * The members of row G's whole-file group that an earlier run had. Without one
 * (?1 is 0) it does not look.
 */
#define FILES_OLD_MEMBERS(G)						\
"from files o where ?1 > 0 and o.dedupe_seq <= ?1 "			\
"and o.digest = " G ".digest and o.size = " G ".size "			\
"and not (o.flags & 1) "

/*
 * Whether the group's target is new this run. If so, the run also moves the
 * older copies onto it (#272). Only then are they counted: a group can have a
 * million of them and one new file, whose run asked for the row of each (0.1 s).
 */
#define FILES_TARGET_IS_NEW	FILES_ELECTED("dedupe_seq > ?1", "g")
#define FILES_OLD_COUNT	"(select count(*) " FILES_OLD_MEMBERS("g") ")"

#define EXTENTS_OLD_MEMBER						\
"exists (select 1 " EXTENTS_OLDER_COPY("e") ")"

/*
 * The sum of the groups' work, `w`, each cut as dext_work() cuts it. total(),
 * a double (exact to 2^53), because sum() fails the query on overflow.
 */
#define SUM_OF_WORK							\
"cast(total(min(w, " G_STRINGIFY(PDEDUPE_GROUP_WORK_MAX) ")) as integer)"

/* WORK, from each group's c new files and the column COL. */
#define COUNT_FILES_GROUPS(WORK, COL, WINDOW, KEY)			\
"select count(w), " SUM_OF_WORK " from ( select " WORK " as w from ( "	\
"    select f.digest as digest, f.size as size, count(*) as c, " COL	\
"    from files f "							\
"    where f.digest is not null and not (f.flags & 1) " WINDOW		\
"    group by " KEY ", f.size) g)"

#define COUNT_FILES_WORK(WINDOW, KEY)					\
	COUNT_FILES_GROUPS(						\
"case when o then size * (c + "						\
"     case when " FILES_TARGET_IS_NEW " then " FILES_OLD_COUNT " - 1 "	\
"          else 0 end) "						\
"     when c > 1 then size * (c - 1) end",				\
"exists (select 1 " FILES_OLD_MEMBERS("f") ") as o ", WINDOW, KEY)

/*
 * The same for the rest of an unfinished pass: the groups behind the key
 * (?3, ?4), for the generations (?1, ?2]. The target can be a file above them,
 * which is not moved here but has all others moved onto it, the older ones
 * too. A group whose only new member is its target, with no older one, is none.
 *
 * Most files are alone with their digest, so whether file i is, is asked before
 * the elections: 4 instead of 10 s for 2M files that are all left, where *_ALL
 * takes 2.4 s. Going in the order of the index was no faster.
 */
#define COUNT_FILES_REST						\
	COUNT_FILES_GROUPS(						\
"case when c > 1 or exists (select 1 from files x "			\
"	where x.digest = g.digest and x.size = g.size "			\
"	and x.id <> g.i and not (x.flags & 1)) "			\
"then nullif(size * (c + case when " FILES_TARGET_IS_NEW		\
"      then " FILES_OLD_COUNT " - "					\
	      FILES_ELECTED("dedupe_seq <= ?2", "g")			\
"      else 0 end), 0) end",						\
"min(f.id) as i ",							\
"and f.dedupe_seq > ?1 and f.dedupe_seq <= ?2 "				\
"and (+f.digest, f.size) > (?3, ?4) ", "+f.digest")

#define COUNT_EXTENTS_WORK(OLD, WINDOW)					\
"select count(w), " SUM_OF_WORK " from ( "				\
"  select case when " OLD " then e.len * count(*) "			\
"              when count(*) > 1 then e.len * (count(*) - 1) end as w "	\
"  from files f cross join extents e on e.fileid = f.id "		\
"  where not " EXTENTS_LEFT_OUT("f") WINDOW				\
"  group by e.digest, e.len)"

#define COUNT_FILES_WORK_SINCE						\
	COUNT_FILES_WORK("and f.dedupe_seq > ?1 ", "+f.digest")
#define COUNT_FILES_WORK_ALL	COUNT_FILES_WORK("", "f.digest")
#define COUNT_EXTENTS_WORK_SINCE					\
	COUNT_EXTENTS_WORK(EXTENTS_OLD_MEMBER, "and f.dedupe_seq > ?1 ")
#define COUNT_EXTENTS_WORK_ALL						\
	COUNT_EXTENTS_WORK("?1 > 0", "")

/*
 * Run `sql` with seq_lo bound to ?1, and of `rest`, if any, the others, and add
 * the first two columns to *a and *b.
 */
static void add_2u64(sqlite3 *db, const char *sql, unsigned int seq_lo,
		     const struct file_pass *rest,
		     uint64_t *a, uint64_t *b)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret;

	ret = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
	if (ret == SQLITE_OK)
		ret = sqlite3_bind_int64(stmt, 1, seq_lo);
	if (ret == SQLITE_OK && rest) {
		sqlite3_bind_int64(stmt, 2, rest->hi);
		sqlite3_bind_blob(stmt, 3, rest->after.digest,
				  sizeof(rest->after.digest), SQLITE_STATIC);
		ret = sqlite3_bind_int64(stmt, 4, (int64_t)rest->after.size);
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
void dbfile_count_dupe_work(struct dbhandle *db,
			    const struct file_pass *pass, unsigned int n,
			    unsigned int extents_lo, bool whole_file_only,
			    uint64_t *groups, uint64_t *bytes)
{
	static const struct file_group_key none = {0};
	uint64_t fgroups = 0, fbytes = 0, egroups = 0, ebytes = 0;

	/*
	 * Whole-file work: a group with an older member counts all its new
	 * members, and a group with only new members counts all but one (see
	 * COUNT_FILES_WORK). Summing per group does not depend on how the
	 * generations are split into passes: across passes the first new member
	 * becomes the older member of the later ones. A group whose elected
	 * target is new this run counts its older members too, as the loader
	 * moves them onto it (FILES_TARGET_IS_NEW, #272).
	 */
	for (const struct file_pass *fp = pass; fp < pass + n; fp++) {
		bool rest = !file_group_key_eq(&fp->after, &none);

		add_2u64(db->db, rest ? COUNT_FILES_REST : fp->lo ?
			 COUNT_FILES_WORK_SINCE : COUNT_FILES_WORK_ALL,
			 fp->lo, rest ? fp : NULL, &fgroups, &fbytes);
	}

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
