/*
 * The dedupe phase's side of the hashfile (dedupe_load.h). The loaders: the
 * hashfile walks the GET_DUPLICATE_* rows (dbfile_each_dupe_*); this builds
 * filerecs, the hash tree and the results trees from them. Moved here from
 * dbfile.c so the hashfile and the model do not use each other. And the sink
 * the workers report to (dedupe_sink_hashfile), so they make no SQL call.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <string.h>

#include "debug.h"
#include "filerec.h"
#include "hash-tree.h"
#include "prune.h"
#include "results-tree.h"
#include "dbfile.h"
#include "file_flags.h"
#include "dedupe_sink.h"
#include "dedupe_load.h"
#include "util.h"

static int new_filerec_row(const struct dbfile_file_row *row, void *priv)
{
	struct filerec **file = priv;

	*file = filerec_new(row->filename, row->fileid, row->size);
	if (!*file)
		return ENOMEM;
	(*file)->ino = row->ino;
	(*file)->refused = row->flags & FILE_DEDUPE_REFUSED;
	(*file)->has_hole = row->flags & FILE_HAS_HOLE;
	(*file)->may_keep = !(row->flags & FILE_RO_SUBVOL) &&
			    (!(row->flags & FILE_HASH_KINDS_KNOWN) ||
			     row->flags & FILE_EXTENT_HASHES);
	return 0;
}

int dedupe_load_one_filerec(struct dbhandle *db, int64_t fileid,
			    struct filerec **file)
{
	*file = NULL;
	return dbfile_get_file_row(db, fileid, new_filerec_row, file);
}

/* Return the cached filerec for fileid, loading it from the db if needed. */
static int find_or_load_filerec(struct dbhandle *db, int64_t fileid,
				struct filerec **file)
{
	int ret;

	*file = filerec_find(fileid);
	if (*file)
		return 0;

	ret = dedupe_load_one_filerec(db, fileid, file);
	if (ret)
		eprintf("Error loading filerec (%"PRIu64") from db\n", fileid);
	return ret;
}

struct block_load {
	struct dbhandle		*db;
	struct hash_tree	*tree;
};

static int load_block_row(const struct dbfile_block_row *row, void *priv)
{
	struct block_load *l = priv;
	struct filerec *file;
	int ret;

	ret = find_or_load_filerec(l->db, row->fileid, &file);
	if (ret)
		return ret;

	ret = insert_hashed_block(l->tree, (unsigned char *)row->digest, file,
				  row->loff);
	if (ret)
		return ENOMEM;
	return 0;
}

int dedupe_load_block_hashes(struct dbhandle *db, struct hash_tree *hash_tree,
			     unsigned int seq_lo, unsigned int seq_hi)
{
	struct block_load l = { .db = db, .tree = hash_tree };

	return dbfile_each_dupe_block(db, seq_lo, seq_hi, load_block_row, &l);
}

struct result_load {
	struct dbhandle		*db;
	struct results_tree	*res;
};

static int load_extent_row(const struct dbfile_extent_row *row, void *priv)
{
	struct result_load *l = priv;
	struct filerec *file;
	int ret;

	ret = find_or_load_filerec(l->db, row->fileid, &file);
	if (ret)
		return ret;

	ret = insert_one_result(l->res, (unsigned char *)row->digest, file,
				row->loff, row->len, row->poff);
	if (ret)
		return ENOMEM;
	return 0;
}

int dedupe_load_extent_hashes(struct dbhandle *db, struct results_tree *res,
			      unsigned int seq_lo, unsigned int seq_hi)
{
	struct result_load l = { .db = db, .res = res };

	return dbfile_each_dupe_extent(db, seq_lo, seq_hi, load_extent_row, &l);
}

static int load_file_row(const struct dbfile_file_row *row, void *priv)
{
	struct result_load *l = priv;
	struct filerec *file;

	file = filerec_find(row->fileid);
	if (!file && new_filerec_row(row, &file))
		return ENOMEM;

	/*
	 * The order of these calls *is* the target election (#197).
	 * GET_DUPLICATE_FILES ranks each group and sorts `is_target desc`
	 * first, insert_extent_list_free() appends, and dedupe_extent_list()
	 * takes list_first_entry() - so the target arrives first and stays
	 * first. Nothing reads the is_target column; loading in the query's
	 * order is what carries it. Do not add an ORDER BY of your own here,
	 * and do not sort de_extents afterwards.
	 */
	if (insert_one_result(l->res, (unsigned char *)row->digest, file, 0,
			      row->size, 0))
		return ENOMEM;
	return 0;
}

int dedupe_load_same_files(struct dbhandle *db, struct results_tree *res,
			   unsigned int seq_lo, unsigned int seq_hi,
			   unsigned int phase_lo)
{
	struct result_load l = { .db = db, .res = res };

	return dbfile_each_dupe_file(db, seq_lo, seq_hi, phase_lo,
				     load_file_row, &l);
}

/*
 * Drop the files row of a member that is gone, or no longer what was scanned:
 * in the open transaction when there is one, else committed by itself.
 */
static bool sink_remove_file(void *arg, const char *filename)
{
	struct dedupe_sink_hashfile *s = arg;

	/* On a stored root that is away. */
	if (s->keep && prune_keep_find(s->keep, filename))
		return false;
	dbfile_lock();
	if (dbfile_remove_file(s->db, filename))
		s->failed = true;
	dbfile_unlock();
	return true;
}

/* The timer hears whether a transaction is open, and since when (0: none). */
static void sink_tell_timer(struct dedupe_sink_hashfile *s, uint64_t since)
{
	g_mutex_lock(&s->mu);
	s->open_since = since;
	g_cond_signal(&s->cond);
	g_mutex_unlock(&s->mu);
}

/*
 * Commit the open transaction. The caller holds dbfile_lock(). A COMMIT that
 * fails may leave it open (SQLITE_BUSY, a deferred constraint): the timer
 * then tries again an age later, so it still never holds the lock unbounded.
 */
static void sink_commit_locked(struct dedupe_sink_hashfile *s)
{
	uint64_t t0 = mono_ns();

	if (dbfile_group_commit(s->db))
		s->failed = true;
	s->commit_ns += mono_ns() - t0;
	s->commits++;
	s->pending = 0;
	if (dbfile_group_open(s->db)) {
		s->begun_ns = mono_ns();
		sink_tell_timer(s, s->begun_ns);
	} else {
		sink_tell_timer(s, 0);
	}
}

/*
 * Commit a transaction once it is max_age_ns old, so it never holds the
 * hashfile's write lock for long while no group comes to commit it (every
 * worker in a long FIDEDUPERANGE). Sleeps on `cond` while none is open; wakes
 * at the deadline of the one open, or when told of another or of the end.
 */
static gpointer sink_timer(gpointer arg)
{
	struct dedupe_sink_hashfile *s = arg;

	g_mutex_lock(&s->mu);
	while (!s->stop) {
		uint64_t since = s->open_since, age;

		if (!since) {
			g_cond_wait(&s->cond, &s->mu);
			continue;
		}
		age = mono_ns() - since;
		if (age < s->max_age_ns) {
			/* At most a second at a time: no overflow at any age. */
			uint64_t us = MIN((s->max_age_ns - age) / 1000 + 1,
					  G_USEC_PER_SEC);

			g_cond_wait_until(&s->cond, &s->mu,
					  g_get_monotonic_time() + (gint64)us);
			continue;
		}
		g_mutex_unlock(&s->mu);
		dbfile_lock();
		/* The transaction it timed, if the count did not commit it. */
		if (s->begun_ns == since) {
			if (dbfile_group_open(s->db)) {
				sink_commit_locked(s);
				s->aged++;
			} else {
				/* SQLite rolled it back by itself. */
				sink_tell_timer(s, 0);
			}
		}
		dbfile_unlock();
		g_mutex_lock(&s->mu);
	}
	g_mutex_unlock(&s->mu);
	return NULL;
}

/* One of a whole-file group's members, waiting for sink_flush(). */
struct sink_member {
	int64_t			fileid;
	int64_t			target;	/* the group's */
	enum dedupe_sink_hashes	hashes;
	bool			accepted;
	unsigned char		layout[DIGEST_LEN];
};

/*
 * By file, but each group's one of SINK_HASHES_KEEP_ONE after everything else:
 * whether another member has kept its rows is only known once those that lose
 * them have. A file two windows report is dropped if one of them says so, in
 * either order: rows that are gone match no layout.
 */
static int cmp_sink_member(const void *a, const void *b)
{
	const struct sink_member *x = a, *y = b;
	bool x_one = x->hashes == SINK_HASHES_KEEP_ONE;
	bool y_one = y->hashes == SINK_HASHES_KEEP_ONE;

	if (x_one != y_one)
		return x_one - y_one;
	return (x->fileid > y->fileid) - (x->fileid < y->fileid);
}

/* Keep a whole-file group's members for sink_flush(). */
static void sink_collect_members(struct dedupe_sink_hashfile *s,
				 const struct dedupe_sink_group *g)
{
	g_mutex_lock(&s->mu);
	g->locked(g->ctx);
	for (unsigned int i = 0; i < g->n; i++) {
		const struct dedupe_sink_row *r = &g->rows[i];
		struct sink_member m = {
			.fileid = r->fileid,
			.target = g->rows[0].fileid,
			.hashes = r->hashes,
			.accepted = r->accepted,
		};

		memcpy(m.layout, r->layout, sizeof(m.layout));
		g_array_append_val(s->members, m);
	}
	g_mutex_unlock(&s->mu);
	atomic_fetch_add(&s->groups, 1);
}

/*
 * Whether a member's extent rows stay: 1, 0, or negative on an error. They were
 * written by its scan. Since then a killed run's dedupe or another program can
 * have given it other extents, which shows in the layout the dedupe just found:
 * rows of extents it does not have would match no other file's.
 */
static int sink_member_keeps(struct dbhandle *db, const struct sink_member *m)
{
	int ret;

	if (m->hashes == SINK_HASHES_DROP)
		return 0;
	if (m->hashes == SINK_HASHES_KEEP_ONE) {
		ret = dbfile_copy_keeps_extents(db, m->fileid, m->target);
		if (ret)
			return ret < 0 ? ret : 0;
	}
	return dbfile_rows_match_layout(db, m->fileid, m->layout);
}

static int sink_settle_member(struct dbhandle *db, const struct sink_member *m)
{
	int ret = sink_member_keeps(db, m);

	if (ret < 0)
		return ret;
	ret = ret ? dbfile_keep_extent_hashes(db, m->fileid) :
		    dbfile_remove_extent_hashes(db, m->fileid);
	if (!ret && m->accepted)
		ret = dbfile_clear_file_flags(db, m->fileid,
					      FILE_DEDUPE_REFUSED);
	return ret;
}

/*
 * One transaction of members, under one hold of the write lock: the first of
 * `*n`, up to max_age_ns, since a member can have any number of rows. `*n` is
 * then how many it took. False when it failed: nothing of it is written then,
 * and `failed` has the next run load the groups again. (A transaction still open
 * here is one whose COMMIT failed.)
 */
static bool sink_commit_members(struct dedupe_sink_hashfile *s,
				const struct sink_member *m, unsigned int *n)
{
	struct dbhandle *db = s->db;
	uint64_t begun, t0;
	unsigned int i = 0;
	int ret;

	dbfile_lock();
	if (dbfile_group_open(db))
		sink_commit_locked(s);
	ret = dbfile_group_begin(db);
	if (!ret) {
		begun = mono_ns();
		while (!ret && i < *n) {
			ret = sink_settle_member(db, &m[i++]);
			if (mono_ns() - begun >= s->max_age_ns)
				break;
		}
		*n = i;
		t0 = mono_ns();
		if (!ret)
			ret = dbfile_group_commit(db);
		s->commit_ns += mono_ns() - t0;
		s->commits++;
		if (ret)
			dbfile_group_rollback(db);
	}
	if (ret)
		s->failed = true;
	dbfile_unlock();
	return !ret;
}

/*
 * Write what sink_collect_members() kept, in the order of the files table: the
 * members of a group are far apart in it, and in the table and the indexes of
 * their extent rows, so written group by group every one dirtied pages of its
 * own.
 */
static void sink_write_members(struct dedupe_sink_hashfile *s)
{
	GArray *members;
	const struct sink_member *m;
	unsigned int n;

	g_mutex_lock(&s->mu);
	members = s->members;
	s->members = g_array_new(FALSE, FALSE, sizeof(struct sink_member));
	g_mutex_unlock(&s->mu);

	g_array_sort(members, cmp_sink_member);
	m = (const struct sink_member *)(const void *)members->data;
	for (unsigned int i = 0; i < members->len; i += n) {
		n = MIN(members->len - i, s->max_files);
		if (!sink_commit_members(s, &m[i], &n))
			break;
	}
	g_array_free(members, TRUE);
}

static void sink_commit_group(void *arg, const struct dedupe_sink_group *g)
{
	struct dedupe_sink_hashfile *s = arg;
	struct dbhandle *db = s->db;

	if (g->whole_file) {
		sink_collect_members(s, g);
		return;
	}
	dbfile_lock();
	g->locked(g->ctx);
	/*
	 * Asked of SQLite, not of `pending`: a transaction it rolled back by
	 * itself (SQLITE_FULL, SQLITE_IOERR) is gone with the rows of the
	 * groups in it, and the next group's rows would otherwise each commit
	 * on their own until the count ran out.
	 */
	if (!dbfile_group_open(db)) {
		if (dbfile_group_begin(db))
			s->failed = true;
		s->pending = 0;
		s->begun_ns = mono_ns();
		if (!s->timer)
			s->timer = g_thread_new("dedupe-commit", sink_timer,
						s);
		sink_tell_timer(s, s->begun_ns);
	}
	for (unsigned int i = 0; i < g->n; i++) {
		const struct dedupe_sink_row *r = &g->rows[i];
		int ret = dbfile_update_extent_poff(db, r->fileid, r->loff,
						    g->len, r->poff);

		if (r->accepted && !ret)
			ret = dbfile_clear_file_flags(db, r->fileid,
						      FILE_DEDUPE_REFUSED);
		if (ret)
			s->failed = true;
	}
	atomic_fetch_add(&s->groups, 1);
	if (++s->pending >= s->max_groups)
		sink_commit_locked(s);
	dbfile_unlock();
}

static void sink_flush(void *arg)
{
	struct dedupe_sink_hashfile *s = arg;

	dbfile_lock();
	if (dbfile_group_open(s->db))
		sink_commit_locked(s);
	dbfile_unlock();
	sink_write_members(s);
}

static void sink_retry_files(void *arg, const unsigned char *digest,
			     const struct dedupe_sink_retry *files,
			     unsigned int n)
{
	struct dedupe_sink_hashfile *s = arg;
	struct dbfile_requeue r = {0};

	/* Two groups that agree in it only share a generation. */
	memcpy(&r.group, digest, sizeof(r.group));
	g_mutex_lock(&s->mu);
	for (unsigned int i = 0; i < n; i++) {
		r.fileid = files[i].fileid;
		r.refused = files[i].refused;
		g_array_append_val(s->retry, r);
	}
	g_mutex_unlock(&s->mu);
}

static void sink_set_has_hole(void *arg, int64_t fileid, bool has_hole)
{
	struct dedupe_sink_hashfile *s = arg;
	struct dbfile_has_hole h = { .fileid = fileid, .has_hole = has_hole };

	g_mutex_lock(&s->mu);
	g_array_append_val(s->holes, h);
	g_mutex_unlock(&s->mu);
}

/* Write what sink_set_has_hole() collected, once no window is left to load. */
static void sink_write_holes(struct dedupe_sink_hashfile *s)
{
	if (!s->holes->len)
		return;
	dbfile_lock();
	if (dbfile_set_has_hole(s->db, (const struct dbfile_has_hole *)
				       (const void *)s->holes->data,
				s->holes->len))
		s->holes_failed = true;
	dbfile_unlock();
}

bool dedupe_sink_hashfile_retries(struct dedupe_sink_hashfile *s)
{
	bool any;

	g_mutex_lock(&s->mu);
	any = s->retry->len > 0;
	g_mutex_unlock(&s->mu);
	return any;
}

int dedupe_sink_hashfile_requeue(struct dedupe_sink_hashfile *s,
				 unsigned int per_generation,
				 struct dbfile_config *cfg)
{
	int ret;

	sink_flush(s);
	dbfile_lock();
	ret = dbfile_requeue_files(s->db,
				   (struct dbfile_requeue *)(void *)s->retry->data,
				   s->retry->len, per_generation, cfg);
	dbfile_unlock();
	return ret;
}

struct dedupe_sink_ops dedupe_sink_hashfile(struct dedupe_sink_hashfile *s,
					    struct dbhandle *db)
{
	*s = (struct dedupe_sink_hashfile){
		.db		= db,
		.max_groups	= DEDUPE_COMMIT_GROUPS,
		.max_age_ns	= DEDUPE_COMMIT_AGE_NS,
		.max_files	= DEDUPE_COMMIT_FILES,
		.retry		= g_array_new(FALSE, FALSE,
					      sizeof(struct dbfile_requeue)),
		.holes		= g_array_new(FALSE, FALSE,
					      sizeof(struct dbfile_has_hole)),
		.members	= g_array_new(FALSE, FALSE,
					      sizeof(struct sink_member)),
	};
	g_mutex_init(&s->mu);
	g_cond_init(&s->cond);
	return (struct dedupe_sink_ops){
		.remove_file	= sink_remove_file,
		.commit_group	= sink_commit_group,
		.retry_files	= sink_retry_files,
		.set_has_hole	= sink_set_has_hole,
		.flush		= sink_flush,
		.arg		= s,
	};
}

void dedupe_sink_hashfile_end(struct dedupe_sink_hashfile *s)
{
	sink_flush(s);
	if (s->timer) {
		g_mutex_lock(&s->mu);
		s->stop = true;
		g_cond_signal(&s->cond);
		g_mutex_unlock(&s->mu);
		g_thread_join(s->timer);
		s->timer = NULL;
	}
	sink_write_holes(s);
	g_array_free(s->retry, TRUE);
	s->retry = NULL;
	g_array_free(s->holes, TRUE);
	s->holes = NULL;
	g_array_free(s->members, TRUE);
	s->members = NULL;
	g_cond_clear(&s->cond);
	g_mutex_clear(&s->mu);
}
