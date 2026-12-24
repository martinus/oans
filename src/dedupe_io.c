/*
 * dedupe_io.c
 *
 * The real system calls behind struct dedupe_io_ops; see dedupe_io.h.
 */

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#include "dedupe_io.h"
#include "longpath.h"

static int sys_close(int fd)
{
	return close(fd);
}

static int sys_fstat(int fd, struct stat *st)
{
	return fstat(fd, st);
}

static int sys_fstatfs(int fd, struct statfs *st)
{
	return fstatfs(fd, st);
}

static int sys_ioctl(int fd, unsigned long request, void *arg)
{
	return ioctl(fd, request, arg);
}

static ssize_t sys_pread(int fd, void *buf, size_t count, off_t offset)
{
	return pread(fd, buf, count, offset);
}

const struct dedupe_io_ops dedupe_io_sys = {
	.longpath_open	= longpath_open,
	.close		= sys_close,
	.fstat		= sys_fstat,
	.fstatfs	= sys_fstatfs,
	.ioctl		= sys_ioctl,
	.pread		= sys_pread,
};

int dedupe_open_listed(const struct dedupe_io_ops *io, const char *path,
		       int mode, struct stat *st, bool *not_regular)
{
	const int flags = mode | O_NOFOLLOW | O_NONBLOCK;
	int fd = io->longpath_open(path, flags | O_NOATIME);
	int err;

	*not_regular = false;
	if (fd == -1 && errno == EPERM)
		fd = io->longpath_open(path, flags);
	if (fd == -1)
		return -1;
	err = io->fstat(fd, st) ? errno : 0;
	*not_regular = !err && !S_ISREG(st->st_mode);
	if (err || *not_regular) {
		io->close(fd);
		errno = err;
		return -1;
	}
	return fd;
}
