/*
 * tsan.h - teach ThreadSanitizer about GLib's synchronization primitives.
 *
 * TSAN derives happens-before edges by instrumenting the code that performs the
 * synchronization. libglib-2.0 is a system library built *without* -fsanitize=
 * thread, and on Linux GMutex/GCond are implemented directly on futex syscalls
 * rather than on pthread_mutex (which TSAN intercepts), so TSAN sees no edge at
 * all across a g_mutex_lock()/g_mutex_unlock() pair. Every correctly-locked
 * critical section then looks like a data race: an unannotated oans scan
 * reported ~145 of them, and a *provably* correct two-thread GMutex program
 * reports one too, which is how this was pinned down.
 *
 * The fix is to publish the edges TSAN cannot see. __tsan_release(addr) on
 * unlock and __tsan_acquire(addr) on lock, keyed by the primitive's own address,
 * reproduce exactly the ordering the primitive already guarantees. Same idea for
 * the pool/queue handoffs, keyed by the item pointer so the edge is no wider
 * than the real one.
 *
 * This is force-included (-include) by the Makefile's SANITIZE=thread build, so
 * no call site changes. It pulls in <glib.h> itself first: the macros below
 * would otherwise mangle GLib's own prototypes, since -include puts this ahead
 * of everything. Outside a TSAN build the whole file is empty.
 *
 * Over-annotating hides real races, so keep the edges tight: annotate the
 * primitive that actually orders the accesses and nothing broader.
 */
#ifndef __OANS_TSAN_H__
#define __OANS_TSAN_H__

/*
 * GCC has no __has_feature, and a #if expression is expanded whole - guarding it
 * with defined(__has_feature) in the same expression does not save us, GCC still
 * chokes on the call. Define it away first, the portable spelling.
 */
#ifndef __has_feature
#define __has_feature(x) 0
#endif

#if defined(__SANITIZE_THREAD__) || __has_feature(thread_sanitizer)

#include <glib.h>
#include <sanitizer/tsan_interface.h>

/* --- GMutex ------------------------------------------------------------- */

static inline void oans_tsan_mutex_lock(GMutex *m)
{
	g_mutex_lock(m);
	__tsan_acquire(m);
}

static inline gboolean oans_tsan_mutex_trylock(GMutex *m)
{
	gboolean got = g_mutex_trylock(m);

	if (got)
		__tsan_acquire(m);
	return got;
}

static inline void oans_tsan_mutex_unlock(GMutex *m)
{
	__tsan_release(m);
	g_mutex_unlock(m);
}

/* --- GCond -------------------------------------------------------------- */

/*
 * g_cond_wait() drops the mutex, blocks, and re-takes it, so mirror that:
 * release before handing the mutex back, acquire once we hold it again. The
 * condition variable itself carries the signaller -> waiter edge.
 */
static inline void oans_tsan_cond_wait(GCond *c, GMutex *m)
{
	__tsan_release(m);
	g_cond_wait(c, m);
	__tsan_acquire(m);
	__tsan_acquire(c);
}

/* The same for a wait with a deadline, which re-takes the mutex either way. */
static inline gboolean oans_tsan_cond_wait_until(GCond *c, GMutex *m,
						 gint64 end_time)
{
	gboolean woken;

	__tsan_release(m);
	woken = g_cond_wait_until(c, m, end_time);
	__tsan_acquire(m);
	__tsan_acquire(c);
	return woken;
}

static inline void oans_tsan_cond_signal(GCond *c)
{
	__tsan_release(c);
	g_cond_signal(c);
}

static inline void oans_tsan_cond_broadcast(GCond *c)
{
	__tsan_release(c);
	g_cond_broadcast(c);
}

/* --- Work handoff: GThreadPool and GAsyncQueue --------------------------- */

/*
 * Keyed on the item, not the pool/queue: a worker only needs to see what the
 * thread that handed it *that* item wrote. Keying on the container instead
 * would order every push against every pop and could bury a real race.
 * The matching acquire happens in the worker/popper via the pop wrapper and
 * oans_tsan_work_acquire().
 */
static inline void oans_tsan_pool_push(GThreadPool *pool, gpointer data,
				       GError **error)
{
	__tsan_release(data);
	g_thread_pool_push(pool, data, error);
}

static inline void oans_tsan_queue_push(GAsyncQueue *q, gpointer data)
{
	__tsan_release(data);
	g_async_queue_push(q, data);
}

static inline gpointer oans_tsan_queue_pop(GAsyncQueue *q)
{
	gpointer data = g_async_queue_pop(q);

	if (data)
		__tsan_acquire(data);
	return data;
}

static inline gpointer oans_tsan_queue_try_pop(GAsyncQueue *q)
{
	gpointer data = g_async_queue_try_pop(q);

	if (data)
		__tsan_acquire(data);
	return data;
}

static inline gpointer oans_tsan_queue_timeout_pop(GAsyncQueue *q,
						   guint64 timeout)
{
	gpointer data = g_async_queue_timeout_pop(q, timeout);

	if (data)
		__tsan_acquire(data);
	return data;
}

/*
 * A GThreadPool worker is entered by GLib itself, so there is no pop call to
 * wrap - the pool trampoline (or the worker) calls this on the item instead.
 */
static inline void oans_tsan_work_acquire(void *item)
{
	if (item)
		__tsan_acquire(item);
}

/*
 * The other end of the pool's lifetime: g_thread_pool_free(wait=TRUE) waits for
 * every task, so whatever the workers wrote is safely visible to the thread that
 * tears the pool down - but GLib recycles pool threads rather than joining them,
 * so TSAN sees no edge and calls the teardown's frees a race. Each worker
 * publishes once it is completely done (after any _cleanup_ handlers have run,
 * which is why this cannot simply be the worker's last statement), and the
 * teardown collects it with oans_tsan_work_collect().
 *
 * Both sides name a *token* the caller owns, not the GThreadPool pointer.
 * Teardown clears that pointer - dedupe_pool = NULL, pool->pool = NULL - and it
 * does so while a worker can still be in its tail, so a worker reading it there
 * is itself a data race. Worse, the read could land after the store and hand a
 * NULL to a `if (pool)` guard, silently skipping the release: the edge would
 * never be published and the teardown's frees would be reported as races
 * *elsewhere*, which is exactly how this surfaced. A token is written once,
 * never cleared, and lives as long as the pool's owner.
 */
static inline void oans_tsan_work_done(void *token)
{
	__tsan_release(token);
}

static inline void oans_tsan_work_collect(void *token)
{
	__tsan_acquire(token);
}

static inline void oans_tsan_pool_free(GThreadPool *pool, gboolean immediate,
				       gboolean wait_)
{
	g_thread_pool_free(pool, immediate, wait_);
	if (wait_ && pool)
		__tsan_acquire(pool);
}

/*
 * Keep no idle pool threads. GLib parks a finished pool's threads on its own
 * unused-thread queue and hands one to the next pool through it; the creating
 * thread allocates that hand-off and the parked thread frees it inside GLib,
 * an edge TSAN cannot see. Fedora's glib frees it through g_free_sized, which
 * tests/tsan.supp matches, but Ubuntu's frees it from an unsymbolized frame,
 * so a second pool in one process (the unit suite's find_dupes pool, then the
 * dedupe pool) failed the TSAN leg there. With none kept, every pool starts
 * its own threads, created through pthread_create, which TSAN does see.
 * Called once from main(), before any pool exists.
 */
static inline void oans_tsan_init(void)
{
	g_thread_pool_set_max_unused_threads(0);
}

#define g_mutex_lock(m)			oans_tsan_mutex_lock(m)
#define g_mutex_trylock(m)		oans_tsan_mutex_trylock(m)
#define g_mutex_unlock(m)		oans_tsan_mutex_unlock(m)
#define g_cond_wait(c, m)		oans_tsan_cond_wait(c, m)
#define g_cond_wait_until(c, m, t)	oans_tsan_cond_wait_until(c, m, t)
#define g_cond_signal(c)		oans_tsan_cond_signal(c)
#define g_cond_broadcast(c)		oans_tsan_cond_broadcast(c)
#define g_thread_pool_push(p, d, e)	oans_tsan_pool_push(p, d, e)
#define g_thread_pool_free(p, i, w)	oans_tsan_pool_free(p, i, w)
#define g_async_queue_push(q, d)	oans_tsan_queue_push(q, d)
#define g_async_queue_pop(q)		oans_tsan_queue_pop(q)
#define g_async_queue_try_pop(q)	oans_tsan_queue_try_pop(q)
#define g_async_queue_timeout_pop(q, t)	oans_tsan_queue_timeout_pop(q, t)

#else	/* not a TSAN build: nothing to annotate */

static inline void oans_tsan_init(void) { }
static inline void oans_tsan_work_acquire(void *item) { (void)item; }
static inline void oans_tsan_work_done(void *token) { (void)token; }
static inline void oans_tsan_work_collect(void *token) { (void)token; }

#endif
#endif	/* __OANS_TSAN_H__ */
