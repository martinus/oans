/*
 * ownership.h - debug-build checks of who may touch what.
 *
 * The dedupe phase's lifetimes are rules, not types: the producer thread owns
 * the filerec registry, a pushed group belongs to its worker, a batch is reaped
 * only once sealed. These macros turn such a rule into an abort that names it,
 * in builds compiled with OANS_OWNERSHIP_CHECKS: DEBUG=1, SANITIZE=..., and the
 * unit suite's own translation units (Makefile). A release build compiles every
 * check, claim and poison here to nothing, so it runs the same instructions as
 * before the checks existed: the release forms drop their arguments unread, so
 * state that only a check reads is declared under the macro too.
 *
 * A check aborts through abort_at() like abort_on(), after one line naming the
 * rule ("ownership rule broken: L1 ..."), which a unit test looks for. The
 * rules (L1, L2, L4, L6) are listed in .claude/rules/dedupe-pipeline.md.
 */
#ifndef OANS_OWNERSHIP_H
#define OANS_OWNERSHIP_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "log.h"

/*
 * The thread a piece of single-threaded state belongs to. pthread_self() is a
 * register read on Linux, and a pthread_t compares with pthread_equal(), so a
 * check costs a call and a compare.
 */
struct thread_owner {
	pthread_t	thread;
	bool		claimed;
};

/*
 * Abort unless `cond`, naming `rule`, in every build: for a check cheap enough
 * to keep (once per batch, say) that release builds always made.
 */
#define	rule_check(cond, rule) do {					\
		if (__builtin_expect(!(cond), 0)) {			\
			log_printf(stderr, "ownership rule broken: %s\n",	\
				   (rule));				\
			abort_at(__FILE__, __LINE__);			\
		}							\
	} while (0)

#ifdef OANS_OWNERSHIP_CHECKS

/* The same, compiled only with the checks. */
#define	ownership_check(cond, rule)	rule_check(cond, rule)

/* The calling thread owns `o` from now on. */
static inline void owner_claim(struct thread_owner *o)
{
	o->thread = pthread_self();
	o->claimed = true;
}

static inline bool owner_is_self(const struct thread_owner *o)
{
	return o->claimed && pthread_equal(o->thread, pthread_self());
}

/* Abort unless the calling thread claimed `o`. */
#define	confined_to(o, rule)	ownership_check(owner_is_self(o), rule)

/*
 * Overwrite an object about to be freed with 0xdb, so a stale reader in a
 * build without a sanitizer sees an implausible value rather than the old one.
 * The empty asm keeps the compiler from dropping the memset as a store to
 * memory that is freed next (gcc does).
 */
static inline void ownership_poison(void *p, size_t n)
{
	memset(p, 0xdb, n);
	__asm__ volatile("" : : "r"(p) : "memory");
}

#else

#define	ownership_check(cond, rule)	do { } while (0)
#define	owner_claim(o)			do { } while (0)
#define	confined_to(o, rule)		do { } while (0)
#define	ownership_poison(p, n)		do { } while (0)

#endif	/* OANS_OWNERSHIP_CHECKS */

#endif	/* OANS_OWNERSHIP_H */
