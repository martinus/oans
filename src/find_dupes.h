#ifndef	__FIND_DUPES_H__
#define	__FIND_DUPES_H__

#include <stdbool.h>

#include "results-tree.h"

/*
 * Search this window's files block by block, adding what matches to @extents.
 * Non-zero if some file was not searched; what the others gave is in @extents.
 */
int find_additional_dedupe(struct results_tree *extents);

/* True when no block-hash search worker is still running. find_additional_
 * dedupe() guarantees this on return; the dedupe producer asserts it before
 * freeing filerecs those workers would be reading (#123). */
bool extents_search_idle(void);

/*
 * The search's slice of the run's configuration, built by the front end from
 * the frozen config. extents_search_init() copies it.
 */
struct search_params {
	unsigned int	nthreads;	/* --search-threads */
	bool		same_file;	/* match a file's extents against itself */
	char		*hashfile;	/* each worker opens it; NULL: in memory */
};

void extents_search_init(const struct search_params *p);
void extents_search_free(void);
#endif	/* __FIND_DUPES_H__ */
