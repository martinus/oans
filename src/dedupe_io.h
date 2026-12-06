#ifndef	__DEDUPE_IO_H__
#define	__DEDUPE_IO_H__

#include <sys/types.h>

struct stat;
struct statfs;

/*
 * Every system call the dedupe phase makes on the files it dedupes, behind one
 * table: opening and closing members (filerec_open()), the "changed since the
 * scan" fstat, the block size, both FIEMAP passes, the prefetch reads and
 * FIDEDUPERANGE itself.
 *
 * The phase takes the table in dedupe_phase_begin() and hands it down to
 * filerec.c, fiemap.c and dedupe.c as an argument, so there is no process-wide
 * "current ops" to swap. oans always passes dedupe_io_sys; the unit suite
 * passes an in-memory filesystem (tests/unit/test_run_dedupe.c), which is what
 * lets it drive the real worker - round splitting, a target that cannot be
 * re-opened, a destination failing in a later round - without a reflink
 * filesystem or root.
 *
 * Each entry has the libc call's contract: the same arguments, the same return
 * value, errno set the same way on failure. A replacement must keep that;
 * callers read errno after a failed call.
 */
struct dedupe_io_ops {
	/* longpath_open(): an absolute path of any length (#117). */
	int	(*longpath_open)(const char *path, int flags);
	int	(*close)(int fd);
	int	(*fstat)(int fd, struct stat *st);
	int	(*fstatfs)(int fd, struct statfs *st);
	/* FIDEDUPERANGE and FS_IOC_FIEMAP, the two this path issues. */
	int	(*ioctl)(int fd, unsigned long request, void *arg);
	ssize_t	(*pread)(int fd, void *buf, size_t count, off_t offset);
};

/* The real system calls. */
extern const struct dedupe_io_ops dedupe_io_sys;

#endif	/* __DEDUPE_IO_H__ */
