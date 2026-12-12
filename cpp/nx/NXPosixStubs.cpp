/*
 * NXPosixStubs.cpp - POSIX calls devkitA64/newlib do not implement.
 *
 * SQLite's unix VFS puts fchown() and geteuid() in its syscall table
 * unconditionally (HAVE_FCHOWN is defined for every non-VxWorks build), so an
 * executable that links the sqlite module needs both symbols. newlib and libnx
 * provide neither. hxcpp-nx patched sqlite3.c to skip them under __NX__;
 * libhxcpp is left untouched here and the symbols are supplied instead.
 *
 * They are weak so a future devkitA64/libnx that adds real versions wins.
 *
 * - fchown() cannot change ownership on HorizonOS: report ENOSYS.
 * - geteuid() feeds SQLite's "am I root?" check. HorizonOS has no uids, and
 *   returning a non-zero value makes SQLite skip the fchown() call above.
 */
#include <errno.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

__attribute__((weak)) int fchown(int fd, uid_t owner, gid_t group)
{
	(void)fd;
	(void)owner;
	(void)group;
	errno = ENOSYS;
	return -1;
}

__attribute__((weak)) uid_t geteuid(void)
{
	return (uid_t)-1;
}

#ifdef __cplusplus
}
#endif
