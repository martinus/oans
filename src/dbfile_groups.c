/*
 * The dedupe phase's whole-file pass: the groups of identical files, one after
 * the other in the order of (digest, size), each whole, in chunks a caller can
 * hold in memory (dedupe_load.c builds the model from them). What is kept here
 * beside a chunk grows with a group larger than one: 8 bytes per member to load.
 *
 * It was one query per window of generations, which loaded a group again for
 * every window with a member of it: 1.47M rows in 14.6 s instead of 1.0M in 2.6
 * on 2M files, half of them in groups of four spread over the tree.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#include <sqlite3.h>

#include "csum.h"
#include "debug.h"
#include "dbfile.h"
#include "dbfile_int.h"

/*
 * Which groups there are, by one of two queries. The first is a walk over all of
 * idx_files_groups from behind the key (?1, ?2) on, a row per file: the groups
 * are counted in C (walk_next()), so there is nothing an old SQLite could plan
 * badly.
 *
 * The digests sort bytewise, and the key before the first is an empty one.
 */
#define FILE_GROUPS_WALK						\
"select digest, size, dedupe_seq, id from files "			\
"where (digest, size) > (?1, ?2) order by digest, size;"

/*
 * The index has the inlined files too, which are in no group, and cannot say so:
 * it holds no flags (CREATE_SEARCH_INDEXES). In source trees they are most of
 * the files that have a copy (92,150 of 109,378 in one), and reading the rows
 * of their groups to find that out took 2.4 s on 2M files. So the walk asks a
 * bitmap by file id, from one read of the table, in its order (0.14 s). It only
 * saves the lookup: the group's statements leave out what the bitmap has not,
 * the ids above MAX_INLINED_ID, which would make it larger than 32 MB.
 */
#define INLINED_FILES	"select id from files where flags & 1;"
#define MAX_INLINED_ID	((int64_t)1 << 28)

/*
 * The second starts from the files of generations (?3, ?4]: their keys behind
 * the same one, each with the rows in the index that have it. For a run with few
 * new files, whose walk would read the index of all the others (FEW_NEW_FILES).
 *
 * `+f.digest`, or SQLite takes the walk to save the sort.
 */
#define NEW_FILE_GROUPS							\
"select f.digest, f.size, (select count(*) from files m "		\
"	where m.digest = f.digest and m.size = f.size) "		\
"from files f where f.dedupe_seq > ?3 and f.dedupe_seq <= ?4 "		\
"and f.digest is not null and not (f.flags & 1) "			\
"and (+f.digest, f.size) > (?1, ?2) "					\
"group by +f.digest, f.size order by +f.digest, f.size;"

#define COUNT_NEW_FILES							\
"select count(*) from files where dedupe_seq > ?1 and dedupe_seq <= ?2;"

/*
 * A group's target, elected as dbfile_count_dupe_work() elects it (#197), and
 * the others with a generation in (?3, ?4], not in the order of the election.
 *
 * Of a member outside of that range only the index entry is read: a group can
 * have a million of them and one file that is new, and the read of their rows
 * goes all over the table.
 */
#define FILE_GROUP_TARGET						\
"select id, dedupe_seq, ino, flags, filename from files "		\
"where id = (select " FILES_ELECTED("id", "g")				\
"	from (select ?1 as digest, ?2 as size) g);"
#define FILE_GROUP_OTHERS						\
"select id, dedupe_seq, ino, flags, filename from files "		\
"where digest = ?1 and size = ?2 "					\
"and dedupe_seq > ?3 and dedupe_seq <= ?4 and id <> ?5 "		\
"and not (flags & 1);"

/*
 * Start from the new files when they are up to a FEW_NEW_FILES-th of all: a walk
 * costs about 0.2 us per file of the hashfile, a lookup 2 us per new one, and on
 * 2M files the two were even at a 13th.
 *
 * With up to ALWAYS_FEW new files the share is not asked: the lookups take less
 * than 40 ms, and counting all files (20 ms on 2M) reads a whole index.
 * MAX_NEW_KEYS bounds the memory, 40 bytes a key.
 */
#define FEW_NEW_FILES	16
#ifndef ALWAYS_FEW		/* the unit suite's is smaller */
#define ALWAYS_FEW	(16 * 1024)
#endif
#define MAX_NEW_KEYS	(1024 * 1024)

struct new_group {
	struct file_group_key	key;
	uint64_t		rows;
};

struct file_member {
	int64_t		fileid;
	uint64_t	ino;
	unsigned int	flags;
	size_t		name;		/* offset in `names` */
};

struct dbfile_file_pass {
	struct dbhandle		*db;
	unsigned int		seq_lo, seq_hi;
	unsigned int		max_members;
	/* The group looked at last. The walk goes on behind it. */
	struct file_group_key	at;
	/* The last one handed over with all its members, if any was. */
	struct file_group_key	done;
	bool			any_done;
	sqlite3_stmt		*target, *others;
	/* FILE_GROUPS_WALK, and the answer of its last step: SQLITE_ROW while it
	 * stands on a row not looked at yet. SQLITE_OK: to be started. */
	sqlite3_stmt		*walk;
	int			walk_at;
	GArray			*inlined;	/* bitmap of uint64_t, by file id */
	/* NEW_FILE_GROUPS' answer (struct new_group) and where the pass is in
	 * it; NULL for the walk. */
	GArray			*new_groups;
	unsigned int		next_new;
	/*
	 * A group's members to load, or those of the part that is next (struct
	 * file_member), the target first, the others by id.
	 *
	 * One with more than max_members goes out in parts: `ids` (int64_t) has
	 * all its members to load, in the same order, and `split` is the first
	 * one of them not handed over (0: no group is split).
	 */
	GArray			*group;
	GArray			*ids;
	unsigned int		split;
	/* The group's target is newer than seq_lo, or one it had before that was
	 * deleted between two parts was. */
	bool			target_new;
	GString			*names;
};

static int prepare(struct dbfile_file_pass *p, const char *sql,
		   sqlite3_stmt **stmt)
{
	int ret = sqlite3_prepare_v2(p->db->db, sql, -1, stmt, NULL);

	if (ret)
		perror_sqlite(ret, "preparing the whole-file pass");
	return ret;
}

/* A copy of the key: the walk moves p->at on while its statement still
 * compares with where it began. */
static int bind_key(sqlite3_stmt *stmt, const struct file_group_key *key)
{
	int ret = sqlite3_bind_blob(stmt, 1, key->digest, sizeof(key->digest),
				    SQLITE_TRANSIENT);

	if (!ret)
		ret = sqlite3_bind_int64(stmt, 2, key->size);
	if (ret)
		perror_sqlite(ret, "binding a whole-file group");
	return ret;
}

/* Columns 0 and 1. A digest of another length is no version's. */
static void read_key(sqlite3_stmt *stmt, struct file_group_key *key)
{
	int len = MIN(sqlite3_column_bytes(stmt, 0), DIGEST_LEN);

	*key = (struct file_group_key){0};
	if (len)
		memcpy(key->digest, sqlite3_column_blob(stmt, 0), len);
	key->size = sqlite3_column_int64(stmt, 1);
}

static bool same_key(const struct file_group_key *a,
		     const struct file_group_key *b)
{
	return a->size == b->size &&
	       !memcmp(a->digest, b->digest, sizeof(a->digest));
}

static bool is_new(const struct dbfile_file_pass *p, int64_t seq)
{
	return seq > p->seq_lo && seq <= p->seq_hi;
}

static bool is_inlined(const struct dbfile_file_pass *p, int64_t id)
{
	return id >= 0 && (uint64_t)id / 64 < p->inlined->len &&
	       g_array_index(p->inlined, uint64_t, id / 64) >> (id % 64) & 1;
}

static int walk_step(struct dbfile_file_pass *p)
{
	p->walk_at = sqlite3_step(p->walk);
	if (p->walk_at == SQLITE_ROW || p->walk_at == SQLITE_DONE)
		return 0;
	perror_sqlite(p->walk_at, "walking the whole-file groups");
	return p->walk_at;
}

/*
 * The next group by the walk that has two members or more and one of them new,
 * into p->at, and how many into *rows. 0 rows: there is none.
 */
static int walk_next(struct dbfile_file_pass *p, uint64_t *rows)
{
	int ret = 0;

	*rows = 0;
	if (p->walk_at == SQLITE_OK) {
		ret = bind_key(p->walk, &p->at);
		if (!ret)
			ret = walk_step(p);
	}
	while (!ret && p->walk_at == SQLITE_ROW) {
		struct file_group_key key;
		bool any_new = false;

		read_key(p->walk, &p->at);
		*rows = 0;
		do {
			if (!is_inlined(p, sqlite3_column_int64(p->walk, 3))) {
				++*rows;
				any_new |= is_new(p, sqlite3_column_int64(
							     p->walk, 2));
			}
			ret = walk_step(p);
			if (p->walk_at == SQLITE_ROW)
				read_key(p->walk, &key);
		} while (p->walk_at == SQLITE_ROW && same_key(&key, &p->at));
		if (!ret && any_new && *rows > 1)
			return 0;
		*rows = 0;
	}
	return ret;
}

static int next_group(struct dbfile_file_pass *p, uint64_t *rows)
{
	const struct new_group *g;

	if (!p->new_groups)
		return walk_next(p, rows);
	*rows = 0;
	if (p->next_new < p->new_groups->len) {
		g = &g_array_index(p->new_groups, struct new_group,
				   p->next_new++);
		p->at = g->key;
		*rows = g->rows;
	}
	return 0;
}

static int add_member(const struct dbfile_file_row *row, void *priv)
{
	struct dbfile_file_pass *p = priv;
	struct file_member m = {
		.fileid = row->fileid, .ino = row->ino, .flags = row->flags,
		.name = p->names->len,
	};

	if (row->filename)
		g_string_append_len(p->names, row->filename,
				    (gssize)strlen(row->filename) + 1);
	g_array_append_val(p->group, m);
	return 0;
}

/* Of p->ids or, as its fileid comes first, p->group. */
static int cmp_id(const void *a, const void *b)
{
	const int64_t *x = a, *y = b;

	return (*x > *y) - (*x < *y);
}

/* The rows of FILE_GROUP_TARGET or _OTHERS, added to p->group, or to p->ids. The
 * last one's generation goes to *seq. */
static int read_members(struct dbfile_file_pass *p, sqlite3_stmt *stmt,
			bool ids_only, int64_t *seq)
{
	int ret;

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		struct dbfile_file_row row = {
			.fileid = sqlite3_column_int64(stmt, 0),
			.ino = sqlite3_column_int64(stmt, 2),
			.flags = sqlite3_column_int(stmt, 3),
		};

		*seq = sqlite3_column_int64(stmt, 1);
		if (ids_only) {
			g_array_append_val(p->ids, row.fileid);
			continue;
		}
		row.filename = (const char *)sqlite3_column_text(stmt, 4);
		add_member(&row, p);
	}
	if (ret == SQLITE_DONE)
		return 0;
	perror_sqlite(ret, "reading a whole-file group");
	return ret;
}

/*
 * The members of group p->at to load, into p->group or p->ids: the target, then
 * by id those that are new. The older ones were deduped onto the target by an
 * earlier run, unless that is new too: then they were deduped onto another one,
 * and move (#272). They also do if a target before this one was new
 * (read_part()): some are on its storage by now, and the others have to follow,
 * whatever the generation of the one elected next.
 *
 * In the rest of a stopped pass the target can be a file scanned since, above
 * seq_hi. They follow it at once, too, though the pass after this one would see
 * to it: a run stopped before that leaves the new ones on its storage, and the
 * next run can elect one of those, which is new in no pass any more.
 */
static int read_group(struct dbfile_file_pass *p, bool ids_only)
{
	GArray *to = ids_only ? p->ids : p->group;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *target = p->target;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *others = p->others;
	int64_t seq = 0;
	int ret = bind_key(target, &p->at);

	g_array_set_size(p->group, 0);
	g_array_set_size(p->ids, 0);
	g_string_truncate(p->names, 0);
	if (!ret)
		ret = read_members(p, target, ids_only, &seq);
	if (ret || !to->len)
		return ret;
	ret = bind_key(others, &p->at);
	if (ret)
		return ret;
	p->target_new |= seq > p->seq_lo;
	sqlite3_bind_int64(others, 3, p->target_new ? -1 : (int64_t)p->seq_lo);
	sqlite3_bind_int64(others, 4, p->seq_hi);
	sqlite3_bind_int64(others, 5, *(const int64_t *)to->data);
	ret = read_members(p, others, ids_only, &seq);
	if (!ret && to->len > 2) {
		guint size = g_array_get_element_size(to);

		qsort(to->data + size, to->len - 1, size, cmp_id);
	}
	return ret;
}

/* One member alone is no group: nothing could be deduped (#323). */
static int hand_over(const struct dbfile_file_pass *p, dbfile_file_row_fn fn,
		     void *priv, uint64_t *loaded)
{
	if (p->group->len < 2)
		return 0;
	*loaded += p->group->len;
	for (unsigned int i = 0; i < p->group->len; i++) {
		const struct file_member *m =
			&g_array_index(p->group, struct file_member, i);
		struct dbfile_file_row row = {
			.fileid = m->fileid, .size = p->at.size, .ino = m->ino,
			.flags = m->flags, .digest = p->at.digest,
			.filename = p->names->str + m->name,
		};
		int ret = fn(&row, priv);

		if (ret)
			return ret;
	}
	return 0;
}

/*
 * Read the next part of the group that is split: the target and max_members
 * others, each looked up by its id. A row can be gone by now, if the dedupe of
 * an earlier part found the file deleted.
 *
 * Without the target the group starts over with the one it elects now. Else this
 * part would settle on its own first member, and no later run bring the two
 * together.
 */
static int read_part(struct dbfile_file_pass *p)
{
	const int64_t *id = &g_array_index(p->ids, int64_t, 0);
	unsigned int end;
	int ret;

	g_array_set_size(p->group, 0);
	g_string_truncate(p->names, 0);
	ret = dbfile_get_file_row(p->db, id[0], add_member, p);
	if (!ret && !p->group->len) {
		ret = read_group(p, true);
		p->split = p->ids->len > 1;
		return ret;
	}
	end = p->split + MIN(p->max_members, p->ids->len - p->split);
	while (!ret && p->split < end)
		ret = dbfile_get_file_row(p->db, id[p->split++], add_member, p);
	if (p->split == p->ids->len)
		p->split = 0;
	return ret;
}

static int load_chunk(struct dbfile_file_pass *p, dbfile_file_row_fn fn,
		      void *priv, uint64_t *loaded)
{
	while (*loaded < p->max_members) {
		uint64_t rows;
		int ret;

		if (!p->split) {
			ret = next_group(p, &rows);
			if (ret || !rows)
				return ret;
			p->target_new = false;
			ret = read_group(p, rows - 1 > p->max_members);
			if (ret)
				return ret;
			p->split = p->ids->len > 1;
		}
		if (p->split) {
			ret = read_part(p);
			if (ret)
				return ret;
		}
		ret = hand_over(p, fn, priv, loaded);
		if (ret)
			return ret;
		if (!p->split) {
			p->done = p->at;
			p->any_done = true;
		}
	}
	return 0;
}

int dbfile_file_pass_next(struct dbfile_file_pass *p, dbfile_file_row_fn fn,
			  void *priv, bool *more)
{
	/* In memory the connection is the workers' too, who may have a
	 * transaction open on it. */
	bool snapshot = !p->db->inmem;
	uint64_t loaded = 0;
	int ret = snapshot ? dbfile_begin_trans(p->db->db) : 0;

	*more = false;
	if (ret)
		return ret;
	ret = load_chunk(p, fn, priv, &loaded);
	*more = !ret && loaded >= p->max_members;
	/* The next chunk seeks its place again: a read transaction held for all
	 * of the pass would keep the WAL from being checkpointed (#261). */
	sqlite3_reset(p->walk);
	p->walk_at = SQLITE_OK;
	if (snapshot && dbfile_commit_trans(p->db->db) && !ret)
		ret = SQLITE_ERROR;
	return ret;
}

bool dbfile_file_pass_done(const struct dbfile_file_pass *p,
			   struct file_group_key *last)
{
	*last = p->done;
	return p->any_done;
}

static int count_new_files(struct dbfile_file_pass *p, uint64_t *count)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret = prepare(p, COUNT_NEW_FILES, &stmt);

	if (ret)
		return ret;
	sqlite3_bind_int64(stmt, 1, p->seq_lo);
	sqlite3_bind_int64(stmt, 2, p->seq_hi);
	ret = sqlite3_step(stmt);
	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "counting the new files");
		return ret;
	}
	*count = sqlite3_column_int64(stmt, 0);
	return 0;
}

/* Whether so few files are new that the pass starts from them. */
static bool few_new_files(uint64_t new_files, uint64_t files)
{
	return new_files <= ALWAYS_FEW ||
	       (new_files <= MAX_NEW_KEYS &&
		new_files <= files / FEW_NEW_FILES);
}

/* The same for the generations of the pass, asking the hashfile. */
static int start_from_new(struct dbfile_file_pass *p, bool *few)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *all = p->db->stmts.count_files;
	uint64_t new_files = 0, files = 0;
	int ret;

	*few = false;
	if (!p->seq_lo)			/* every file is new */
		return 0;
	ret = count_new_files(p, &new_files);
	if (ret)
		return ret;
	if (new_files > ALWAYS_FEW) {
		ret = sqlite3_step(all);
		if (ret != SQLITE_ROW) {
			perror_sqlite(ret, "counting the files");
			return ret;
		}
		files = sqlite3_column_int64(all, 0);
	}
	*few = few_new_files(new_files, files);
	return 0;
}

static int read_new_groups(struct dbfile_file_pass *p)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret = prepare(p, NEW_FILE_GROUPS, &stmt);

	if (ret)
		return ret;
	p->new_groups = g_array_new(FALSE, FALSE, sizeof(struct new_group));
	ret = bind_key(stmt, &p->at);
	if (ret)
		return ret;
	sqlite3_bind_int64(stmt, 3, p->seq_lo);
	sqlite3_bind_int64(stmt, 4, p->seq_hi);
	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		struct new_group g = { .rows = sqlite3_column_int64(stmt, 2) };

		read_key(stmt, &g.key);
		if (g.rows > 1)
			g_array_append_val(p->new_groups, g);
	}
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "looking up the new files' groups");
		return ret;
	}
	return 0;
}

static int read_inlined(struct dbfile_file_pass *p)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret = prepare(p, INLINED_FILES, &stmt);

	if (ret)
		return ret;
	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		int64_t id = sqlite3_column_int64(stmt, 0);

		if (id < 0 || id > MAX_INLINED_ID)
			continue;
		if (id / 64 >= p->inlined->len)
			g_array_set_size(p->inlined, id / 64 + 1);
		g_array_index(p->inlined, uint64_t, id / 64) |= 1ULL << (id % 64);
	}
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "looking up the inlined files");
		return ret;
	}
	return 0;
}

static int open_pass(struct dbfile_file_pass *p, bool few)
{
	int ret = prepare(p, FILE_GROUP_TARGET, &p->target);

	if (!ret)
		ret = prepare(p, FILE_GROUP_OTHERS, &p->others);
	if (!ret && few)
		return read_new_groups(p);
	if (!ret)
		ret = prepare(p, FILE_GROUPS_WALK, &p->walk);
	return ret ? ret : read_inlined(p);
}

static struct dbfile_file_pass *new_pass(struct dbhandle *db,
					 unsigned int seq_lo,
					 unsigned int seq_hi,
					 const struct file_group_key *after,
					 unsigned int max_members)
{
	struct dbfile_file_pass *p = g_new0(struct dbfile_file_pass, 1);

	*p = (struct dbfile_file_pass){
		.db = db, .seq_lo = seq_lo, .seq_hi = seq_hi,
		.max_members = max_members,
		.group = g_array_new(FALSE, FALSE, sizeof(struct file_member)),
		.ids = g_array_new(FALSE, FALSE, sizeof(int64_t)),
		.names = g_string_new(NULL),
		.inlined = g_array_new(FALSE, TRUE, sizeof(uint64_t)),
	};
	if (after)
		p->at = *after;
	return p;
}

struct dbfile_file_pass *dbfile_file_pass_begin(struct dbhandle *db,
						unsigned int seq_lo,
						unsigned int seq_hi,
						const struct file_group_key *after,
						unsigned int max_members)
{
	struct dbfile_file_pass *p = new_pass(db, seq_lo, seq_hi, after,
					      max_members);
	bool few;

	if (start_from_new(p, &few) || open_pass(p, few)) {
		dbfile_file_pass_end(p);
		return NULL;
	}
	return p;
}

void dbfile_file_pass_end(struct dbfile_file_pass *p)
{
	if (!p)
		return;
	sqlite3_finalize(p->target);
	sqlite3_finalize(p->others);
	sqlite3_finalize(p->walk);
	if (p->new_groups)
		g_array_free(p->new_groups, TRUE);
	g_array_free(p->group, TRUE);
	g_array_free(p->ids, TRUE);
	g_array_free(p->inlined, TRUE);
	g_string_free(p->names, TRUE);
	g_free(p);
}
