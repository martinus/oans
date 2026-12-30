/*
 * One file's rows: what the scan stores and reads back per file (the files row,
 * its digest, block and extent hashes, checkpoints #159, layout copies #206),
 * and the row updates and removals of the dedupe phase.
 */

#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include <sqlite3.h>

#include "csum.h"
#include "debug.h"
#include "fiemap.h"
#include "row_state.h"
#include "term.h"
#include "util.h"
#include "dbfile.h"
#include "dbfile_int.h"

/* Bind `n` numbers to `stmt`, in order, and run it. */
static int run_with_numbers(sqlite3_stmt *stmt, const uint64_t *val, int n)
{
	int ret = 0;

	for (int i = 0; i < n && !ret; i++)
		ret = sqlite3_bind_int64(stmt, i + 1, val[i]);
	if (ret) {
		perror_sqlite(ret, "binding values");
		return ret;
	}
	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "executing statement");
		return ret;
	}
	return 0;
}

int dbfile_update_extent_poff(struct dbhandle *db, int64_t fileid,
			      uint64_t loff, uint64_t len, uint64_t poff)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *exact = db->stmts.update_extent_poff;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *forget = db->stmts.forget_extent_poff;
	int ret = run_with_numbers(exact, (uint64_t[]){ poff, fileid, loff, len }, 4);

	/* An extent group's member is a row, and done here. */
	if (ret || sqlite3_changes(db->db))
		return ret;
	return run_with_numbers(forget, (uint64_t[]){ fileid, loff, len }, 3);
}

/* What files.path_hash holds for a path in this hashfile. */
static uint64_t path_hash(const struct dbhandle *db, const char *path)
{
	return db->clustered_paths ? csum_path_clustered(path) : csum_path(path);
}

/* Returns 0 on error, and the inserted rowid on success */
int64_t dbfile_store_file_info(struct dbhandle *db, struct file *dbfile)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.write_file;

	ret = sqlite3_bind_int64(stmt, 1, dbfile->ino);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 2, dbfile->subvol);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_text(stmt, 3, dbfile->filename, -1, SQLITE_STATIC);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 4, path_hash(db, dbfile->filename));
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 5, dbfile->size);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 6, dbfile->mtime);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int(stmt, 7, dbfile->dedupe_seq);
	if (ret)
		goto bind_error;

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "executing sql");
		goto out_error;
	}

	return sqlite3_last_insert_rowid(db->db);

bind_error:
	if (ret)
		perror_sqlite(ret, "binding values");
out_error:
	return 0;
}

/* Step a statement that returns no rows, reporting anything but a clean end. */
static int step_done(sqlite3_stmt *stmt)
{
	int ret = sqlite3_step(stmt);

	if (ret == SQLITE_DONE)
		return 0;

	perror_sqlite(ret, "executing statement");
	return ret;
}

/* Run a statement whose only parameter is a fileid. */
static int run_by_fileid(sqlite3_stmt *stmt, int64_t fileid)
{
	int ret = sqlite3_bind_int64(stmt, 1, fileid);

	if (ret) {
		perror_sqlite(ret, "binding values");
		return ret;
	}
	return step_done(stmt);
}

/* ... and one that takes a second value after it. */
static int run_by_fileid_arg(sqlite3_stmt *stmt, int64_t fileid, uint64_t arg)
{
	int ret = sqlite3_bind_int64(stmt, 2, arg);

	if (ret) {
		perror_sqlite(ret, "binding values");
		return ret;
	}
	return run_by_fileid(stmt, fileid);
}

int dbfile_remove_extent_hashes(struct dbhandle *db, int64_t fileid)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.remove_extent_hashes;
	int ret = run_by_fileid_arg(stmt, fileid, 0);

	if (ret)
		return ret;
	return dbfile_row_event(db, fileid, ROW_EXTENTS_DROPPED);
}

int dbfile_remove_block_hashes(struct dbhandle *db, int64_t fileid)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.remove_block_hashes;
	int ret = run_by_fileid_arg(stmt, fileid, 0);

	if (ret)
		return ret;
	return dbfile_row_event(db, fileid, ROW_BLOCKS_DROPPED);
}

int dbfile_keep_extent_hashes(struct dbhandle *db, int64_t fileid)
{
	return dbfile_row_event(db, fileid, ROW_EXTENTS_KEPT);
}

int dbfile_copy_keeps_extents(struct dbhandle *db, int64_t fileid,
			      int64_t target)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.copy_keeps_extents;
	int ret = sqlite3_bind_int64(stmt, 1, fileid);

	if (!ret)
		ret = sqlite3_bind_int64(stmt, 2, target);
	if (!ret)
		ret = sqlite3_step(stmt);
	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "looking for a copy with extent hashes");
		return -1;
	}
	return sqlite3_column_int(stmt, 0);
}

int dbfile_rows_match_layout(struct dbhandle *db, int64_t fileid,
			     const unsigned char *layout)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.select_layout;
	unsigned char digest[DIGEST_LEN];
	struct running_checksum c;
	int ret = sqlite3_bind_int64(stmt, 1, fileid);

	if (ret) {
		perror_sqlite(ret, "binding values");
		return -1;
	}
	running_checksum_init(&c);
	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW)
		layout_digest_add(&c, sqlite3_column_int64(stmt, 0),
				  sqlite3_column_int64(stmt, 2));
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "reading a file's extent layout");
		return -1;
	}
	running_checksum_digest(&c, digest);
	/* No row at all matches none: fiemap_layout_digest() refuses that. */
	return !memcmp(digest, layout, DIGEST_LEN);
}

int dbfile_remove_hashes_from(struct dbhandle *db, int64_t fileid, uint64_t loff)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *b = db->stmts.remove_block_hashes;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *e = db->stmts.remove_extent_hashes;

	ret = run_by_fileid_arg(b, fileid, loff);
	if (ret)
		return ret;
	return run_by_fileid_arg(e, fileid, loff);
}

int dbfile_remove_hashes(struct dbhandle *db, int64_t fileid)
{
	return dbfile_remove_hashes_from(db, fileid, 0);
}

int dbfile_store_block_hashes(struct dbhandle *db, int64_t fileid,
				uint64_t nb_hash, const struct block_csum *hashes)
{
	int ret;
	uint64_t i;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.insert_block;

	for (i = 0; i < nb_hash; i++) {
		ret = sqlite3_bind_int64(stmt, 1, fileid);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_int64(stmt, 2, hashes[i].loff);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_blob(stmt, 3, hashes[i].digest, DIGEST_LEN,
					SQLITE_STATIC);
		if (ret)
			goto bind_error;

		ret = sqlite3_step(stmt);
		if (ret != SQLITE_DONE) {
			perror_sqlite(ret, "executing statement");
			goto out_error;
		}

		sqlite3_reset(stmt);
	}

	ret = 0;
bind_error:
	if (ret)
		perror_sqlite(ret, "binding values");
out_error:

	return ret;
}

int dbfile_update_scanned_file(struct dbhandle *db, int64_t fileid,
				unsigned char *digest, unsigned int flags,
				unsigned int nr_extents)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.update_scanned_file;

	ret = sqlite3_bind_blob(stmt, 1, digest, DIGEST_LEN,
				SQLITE_STATIC);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 2, flags);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 3, fileid);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 4, nr_extents);
	if (ret)
		goto bind_error;

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "executing statement");
		goto out_error;
	}

	ret = 0;
bind_error:
	if (ret)
		perror_sqlite(ret, "binding values");
out_error:
	return ret;
}

int dbfile_store_checkpoint(struct dbhandle *db, int64_t fileid,
			    const struct scan_checkpoint *cp)
{
	int ret;
	size_t len = running_checksum_state_size();
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.write_checkpoint;

	ret = sqlite3_bind_int64(stmt, 1, fileid);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 2, cp->loff);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 3, cp->size);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 4, cp->mtime);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_blob(stmt, 5, cp->file_state, len, SQLITE_STATIC);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 6, cp->ext_loff);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 7, cp->ext_len);
	if (ret)
		goto bind_error;
	ret = cp->has_ext_state ?
		sqlite3_bind_blob(stmt, 8, cp->ext_state, len, SQLITE_STATIC) :
		sqlite3_bind_null(stmt, 8);
	if (ret)
		goto bind_error;

	return step_done(stmt);

bind_error:
	perror_sqlite(ret, "binding values");
	return ret;
}

/*
 * Read one file's checkpoint into the caller's buffers, which must each hold
 * running_checksum_state_size() bytes.
 *
 * False when there is no checkpoint, or when a stored state is not exactly that
 * size - a blob written by a build whose snapshot differed, which is unreadable
 * here for the same reason a foreign one is (running_checksum_restore() would
 * refuse it a moment later anyway).
 */
bool dbfile_load_checkpoint(struct dbhandle *db, int64_t fileid,
			    struct scan_checkpoint *cp)
{
	int ret;
	size_t len = running_checksum_state_size();
	int ext_len;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.select_checkpoint;

	ret = sqlite3_bind_int64(stmt, 1, fileid);
	if (ret) {
		perror_sqlite(ret, "binding fileid");
		return false;
	}

	ret = sqlite3_step(stmt);
	if (ret == SQLITE_DONE)
		return false;
	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "fetching a checkpoint");
		return false;
	}

	ext_len = sqlite3_column_bytes(stmt, 6);
	if ((size_t)sqlite3_column_bytes(stmt, 3) != len ||
	    (ext_len != 0 && (size_t)ext_len != len))
		return false;

	cp->loff = sqlite3_column_int64(stmt, 0);
	cp->size = sqlite3_column_int64(stmt, 1);
	cp->mtime = sqlite3_column_int64(stmt, 2);
	memcpy(cp->file_state, sqlite3_column_blob(stmt, 3), len);
	cp->ext_loff = sqlite3_column_int64(stmt, 4);
	cp->ext_len = sqlite3_column_int64(stmt, 5);
	cp->has_ext_state = ext_len != 0;
	if (cp->has_ext_state)
		memcpy(cp->ext_state, sqlite3_column_blob(stmt, 6), len);

	return true;
}

int dbfile_load_checkpointed_paths(struct dbhandle *db, char ***out, int *nout)
{
	/*
	 * Biggest remainder first, which is the order the csum queue wants them
	 * in anyway - though the queue re-sorts, so this is only a tie-break.
	 */
	return load_string_rows(db->db,
				"select f.filename from scan_checkpoints c "
				"join files f on f.id = c.fileid "
				"order by f.size - c.loff desc;", out, nout);
}

int dbfile_remove_checkpoint(struct dbhandle *db, int64_t fileid)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.delete_checkpoint;
	return run_by_fileid(stmt, fileid);
}

int dbfile_layout_matches(struct dbhandle *db, int64_t donor,
			  const struct fiemap *fm)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.select_layout;
	unsigned int i = 0;
	int ret;

	ret = sqlite3_bind_int64(stmt, 1, donor);
	if (ret) {
		perror_sqlite(ret, "binding values");
		return -1;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		const struct fiemap_extent *e;

		if (i >= fm->fm_mapped_extents)
			return 0;		/* donor has more records */
		e = &fm->fm_extents[i++];
		if ((uint64_t)sqlite3_column_int64(stmt, 0) != e->fe_logical ||
		    (uint64_t)sqlite3_column_int64(stmt, 1) != e->fe_physical ||
		    (uint64_t)sqlite3_column_int64(stmt, 2) != e->fe_length)
			return 0;
	}

	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "reading a donor's extent layout");
		return -1;
	}

	/* Zero rows means the donor stored no extents at all - nothing to
	 * verify against, so decline. */
	return i == fm->fm_mapped_extents && i > 0;
}

int dbfile_copy_scanned_file(struct dbhandle *db, int64_t dst, int64_t donor,
			     unsigned int flags)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *ext = db->stmts.copy_extent_hashes;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *blk = db->stmts.copy_block_hashes;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *row = db->stmts.copy_scanned_file;
	int ret;

	/* ?1 = destination, ?2 = donor - run_by_fileid_arg()'s shape exactly. */
	ret = run_by_fileid_arg(ext, dst, donor);
	/* Under the write lock, once per small file: not for no rows. */
	if (!ret && flags & FILE_BLOCK_HASHES)
		ret = run_by_fileid_arg(blk, dst, donor);
	if (!ret)
		ret = sqlite3_bind_int64(row, 3, flags);
	if (!ret)
		ret = run_by_fileid_arg(row, dst, donor);
	if (ret)
		perror_sqlite(ret, "copying a donor's hashes");
	return ret;
}

int dbfile_update_dedupe_seq(struct dbhandle *db, int64_t fileid, uint64_t seq)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.update_dedupe_seq;
	return run_by_fileid_arg(stmt, fileid, seq);
}

/* By file, its smallest group first. */
static int cmp_requeue_file(const void *a, const void *b)
{
	const struct dbfile_requeue *x = a, *y = b;

	return x->fileid == y->fileid ? cmp_u64(&x->group, &y->group) :
	       x->fileid < y->fileid ? -1 : 1;
}

/* One entry per file, sorted by group; returns how many are left. */
static unsigned int merge_requeue(struct dbfile_requeue *files, unsigned int n)
{
	unsigned int m = 0;

	if (!n)
		return 0;
	qsort(files, n, sizeof(*files), cmp_requeue_file);
	for (unsigned int i = 1; i < n; i++) {
		if (files[i].fileid == files[m].fileid)
			files[m].refused |= files[i].refused;
		else
			files[++m] = files[i];
	}
	/* `group` comes first. */
	qsort(files, m + 1, sizeof(*files), cmp_u64);
	return m + 1;
}

static int requeue_file(struct dbhandle *db, const struct dbfile_requeue *file,
			uint64_t seq, uint64_t watermark)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.requeue_file;
	int ret = run_with_numbers(stmt, (uint64_t[]){ file->fileid, seq,
						       watermark }, 3);

	if (ret || !file->refused)
		return ret;
	return dbfile_row_event(db, file->fileid, ROW_REFUSED);
}

/* Commit the open transaction, or roll it back if a step of it failed with
 * `ret`. Returns the first error. */
static int end_trans(struct dbhandle *db, int ret)
{
	if (!ret)
		ret = dbfile_commit_trans(db->db);
	if (ret)
		dbfile_group_rollback(db);
	return ret;
}

int dbfile_requeue_files(struct dbhandle *db, struct dbfile_requeue *files,
			 unsigned int n, unsigned int per_generation,
			 struct dbfile_config *cfg)
{
	const uint64_t top = dbfile_config_top_seq(cfg);
	uint64_t seq = top + 1;
	unsigned int in_seq = 0;
	int ret = dbfile_begin_trans(db->db);

	if (ret)
		return ret;
	n = merge_requeue(files, n);
	for (unsigned int i = 0; !ret && i < n; i++) {
		if (i && files[i].group != files[i - 1].group &&
		    in_seq >= per_generation) {
			seq++;
			in_seq = 0;
		}
		ret = requeue_file(db, &files[i], seq, top);
		in_seq++;
	}
	if (!ret)
		ret = dbfile_sync_config(db, cfg);
	return end_trans(db, ret);
}

int dbfile_set_has_hole(struct dbhandle *db, const struct dbfile_has_hole *files,
			unsigned int n)
{
	int ret = dbfile_begin_trans(db->db);

	if (ret)
		return ret;
	for (unsigned int i = 0; !ret && i < n; i++)
		ret = dbfile_row_event(db, files[i].fileid, files[i].has_hole ?
				       ROW_GOT_HOLE : ROW_LOST_HOLES);
	return end_trans(db, ret);
}

/* Set and clear these bits of a row, leaving the others as they are. */
static int change_file_flags(struct dbhandle *db, int64_t fileid,
			     struct row_change c)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.change_file_flags;

	return run_with_numbers(stmt, (uint64_t[]){ fileid, c.set, c.clear }, 3);
}

int dbfile_row_event(struct dbhandle *db, int64_t fileid, enum row_event event)
{
	return change_file_flags(db, fileid, row_change(event));
}

int dbfile_add_file_flags(struct dbhandle *db, int64_t fileid,
			  unsigned int flags)
{
	return change_file_flags(db, fileid, (struct row_change){ .set = flags });
}

int dbfile_set_file_flags(struct dbhandle *db, int64_t fileid,
			  unsigned int flags)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.set_file_flags;
	return run_by_fileid_arg(stmt, fileid, flags);
}

unsigned int dbfile_stored_hash_kinds(struct dbhandle *db, int64_t fileid)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.stored_hash_kinds;
	int ret;

	ret = sqlite3_bind_int64(stmt, 1, fileid);
	if (ret) {
		perror_sqlite(ret, "binding values");
		return 0;
	}
	ret = sqlite3_step(stmt);
	if (ret != SQLITE_ROW) {
		if (ret != SQLITE_DONE)
			perror_sqlite(ret, "asking which hashes a file has");
		return 0;
	}
	return (sqlite3_column_int(stmt, 0) ? FILE_EXTENT_HASHES : 0) |
	       (sqlite3_column_int(stmt, 1) ? FILE_BLOCK_HASHES : 0);
}

bool dbfile_may_have_copy(struct dbhandle *db, int64_t fileid)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.may_have_copy;
	int ret = sqlite3_bind_int64(stmt, 1, fileid);

	if (ret) {
		perror_sqlite(ret, "binding values");
		return false;
	}
	ret = sqlite3_step(stmt);
	if (ret != SQLITE_ROW) {
		if (ret != SQLITE_DONE)
			perror_sqlite(ret, "looking for a file's copies");
		return false;
	}
	return sqlite3_column_int(stmt, 0);
}

int dbfile_store_extent_hashes(struct dbhandle *db, int64_t fileid,
				uint64_t nb_hash, const struct extent_csum *hashes)
{
	int ret;
	uint64_t i;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.insert_extent;

	for (i = 0; i < nb_hash; i++) {
		/*
		 * If len == 0, then this extent was never scanned and
		 * must be skipped.
		 */
		if (hashes[i].len == 0)
			continue;

		ret = sqlite3_bind_int64(stmt, 1, fileid);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_int64(stmt, 2, hashes[i].loff);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_int64(stmt, 3, hashes[i].poff);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_int64(stmt, 4, hashes[i].len);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_blob(stmt, 5, hashes[i].digest, DIGEST_LEN,
					SQLITE_STATIC);
		if (ret)
			goto bind_error;

		ret = sqlite3_step(stmt);
		if (ret != SQLITE_DONE) {
			perror_sqlite(ret, "executing statement");
			goto out_error;
		}

		sqlite3_reset(stmt);
	}

	ret = 0;
bind_error:
	if (ret)
		perror_sqlite(ret, "binding values");
out_error:

	return ret;
}

int dbfile_remove_file(struct dbhandle *db, const char *filename)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.delete_file;

	if (debug) {
		declare_display_path(disp, filename);

		dprintf("Remove file \"%s\" from the db\n", disp);
	}

	ret = sqlite3_bind_int64(stmt, 1, path_hash(db, filename));
	if (ret) {
		perror_sqlite(ret, "binding path_hash for sql");
		return ret;
	}

	ret = sqlite3_bind_text(stmt, 2, filename, -1, SQLITE_STATIC);
	if (ret) {
		perror_sqlite(ret, "binding filename for sql");
		return ret;
	}

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "executing sql");
		return ret;
	}

	return 0;
}

/* Check if the data in the hashfile is in synced with the disk.
 * Returns false only if they match.
 * Returns true if not, or if there is not data found, or on error.
 */
int dbfile_describe_file(struct dbhandle *db, uint64_t ino, uint64_t subvol,
				struct file *dbfile)
{
	int ret;
	char *buf;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.select_file_changes;

	/* in-memory databases has no wal support,
	 * so we must do the lock by ourselves
	 */
	if (db->inmem)
		dbfile_lock();

	ret = sqlite3_bind_int64(stmt, 1, ino);
	if (ret) {
		perror_sqlite(ret, "binding values");
		goto out;
	}

	ret = sqlite3_bind_int64(stmt, 2, subvol);
	if (ret) {
		perror_sqlite(ret, "binding values");
		goto out;
	}

	ret = sqlite3_step(stmt);
	if (ret == SQLITE_DONE) {
		ret = 0;
		goto out;
	}

	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "fetching a file");
		goto out;
	}

	dbfile->mtime = sqlite3_column_int64(stmt, 0);
	dbfile->size = sqlite3_column_int64(stmt, 1);

	buf = (char *)sqlite3_column_text(stmt, 2);
	if (file_set_filename(dbfile, buf)) {
		ret = ENOMEM;
		goto out;
	}

	dbfile->id = sqlite3_column_int64(stmt, 3);
	/* A digest of another length is a damaged row: hash the file again. */
	dbfile->digest_valid = sqlite3_column_bytes(stmt, 4) == DIGEST_LEN;
	if (dbfile->digest_valid)
		memcpy(dbfile->digest, sqlite3_column_blob(stmt, 4), DIGEST_LEN);
	dbfile->flags = sqlite3_column_int(stmt, 5);

	ret = 0;

out:
	if (db->inmem)
		dbfile_unlock();
	return ret;
}

