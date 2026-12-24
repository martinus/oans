#ifndef	__FIND_DUPES_H__
#define	__FIND_DUPES_H__

#include <stdbool.h>

#include "hash-tree.h"
#include "results-tree.h"

/*
 * Search the files whose blocks were loaded into @tree for a window block by
 * block, adding the runs to dedupe to @extents. Files of generations up to @seq_lo, the window's lower
 * bound, are only compared with. Non-zero if some file was not searched; what
 * the others gave is in @extents.
 *
 * No block is in two of the runs' destinations, nor in a destination and a
 * source. That holds against the window's whole-file and extent groups too, but
 * only the blocks that share an extent once those are deduped do: dedupe them
 * first.
 */
int find_additional_dedupe(struct hash_tree *tree, struct results_tree *extents,
			   unsigned int seq_lo);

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
