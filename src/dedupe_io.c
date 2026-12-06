/*
 * dedupe_io.c
 *
 * The real system calls behind struct dedupe_io_ops; see dedupe_io.h.
 */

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
