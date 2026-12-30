/*
 * Fixture builders for the tests of struct dedupe_driver, which are in four
 * translation units: test_scan_phase.c, test_dedupe_marks.c, test_dupes_list.c
 * and test_dedupe_stream.c, test_dedupe_driver.c. Included after suite.h. Why
 * `[[maybe_unused]]`: fixtures.h.
 */

#ifndef OANS_TEST_DRIVER_FIXTURES_H
#define OANS_TEST_DRIVER_FIXTURES_H

#include "dedupe_driver.h"

[[maybe_unused]] static const struct dbfile_config new_config = {0};

/* A hashfile in a fresh scratch directory, its config read as main() does. */
[[maybe_unused]] static struct dbhandle *dd_hashfile(struct dedupe_driver *dd,
						     char *dir, char **path)
{
	struct dbhandle *db;

	scratch_make(dir, "driver");
	*path = g_strdup_printf("%s/h.db", dir);
	db = dbfile_open_handle(*path);
	if (!db || dedupe_driver_load_config(dd, db))
		abort();
	return db;
}

[[maybe_unused]] static struct dbfile_config dd_stored(struct dbhandle *db)
{
	struct dbfile_config cfg;

	if (dbfile_get_config(db, &cfg))
		abort();
	return cfg;
}

/* A file of 8 KiB, all with the same bytes, and its row. A worker commits no
 * group whose members are gone. */
[[maybe_unused]] static int64_t dd_dupe(struct dbhandle *db, const char *dir,
					const char *name, unsigned int dig,
					unsigned int seq,
					unsigned int nr_extents)
{
	char f[PATH_MAX];
	struct stat st;

	scratch_file(dir, name, 8192, 1, f);
	if (stat(f, &st))
		abort();
	return put_dupe(db, f, st.st_ino, dig, 8192, seq, 0, nr_extents);
}

#endif /* OANS_TEST_DRIVER_FIXTURES_H */
