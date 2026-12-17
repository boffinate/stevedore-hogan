/*
 * Test-only LD_PRELOAD fault injector.  The control file contains two lines:
 * the owned RocksDB directory prefix and the path for the fired witness.
 * Matching only a WAL descriptor prevents an injected error from being
 * mistaken for a Varnish log or unrelated test-file failure.
 */
#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int sync_fn_t(int);

static sync_fn_t     *real_fdatasync;
static sync_fn_t     *real_fsync;
static _Atomic int    claimed;
static pthread_once_t resolve_once = PTHREAD_ONCE_INIT;

static void resolve_sync(void)
{
	real_fdatasync = (sync_fn_t *)dlsym(RTLD_NEXT, "fdatasync");
	real_fsync = (sync_fn_t *)dlsym(RTLD_NEXT, "fsync");
}

static int has_log_suffix(const char *path)
{
	const char *base;
	size_t	    len;

	base = strrchr(path, '/');
	base = base == NULL ? path : base + 1;
	len = strlen(base);
	return len > 4 && !strcmp(base + len - 4, ".log");
}

static int read_control(char *prefix, size_t prefix_len, char *fired, size_t fired_len)
{
	char	    buf[PATH_MAX * 2 + 3];
	char	   *nl;
	ssize_t	    n;
	int	    fd;
	const char *control;

	control = getenv("HOGAN_WAL_FAULT_CONTROL");
	if (control == NULL || *control == '\0')
		return 0;
	fd = open(control, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof buf - 1);
	(void)close(fd);
	if (n <= 2)
		return 0;
	buf[n] = '\0';
	nl = strchr(buf, '\n');
	if (nl == NULL || nl == buf || nl[1] == '\0')
		return 0;
	*nl++ = '\0';
	if (strchr(nl, '\n') != NULL)
		*strchr(nl, '\n') = '\0';
	if (*nl == '\0' || buf[0] != '/' || nl[0] != '/' || buf[strlen(buf) - 1] != '/' ||
	    strlen(buf) >= prefix_len || strlen(nl) >= fired_len)
		return 0;
	(void)strcpy(prefix, buf);
	(void)strcpy(fired, nl);
	return 1;
}

static int inject_wal_eio(int fd)
{
	char	    target[PATH_MAX + 1];
	char	    procfd[64];
	char	    prefix[PATH_MAX + 1];
	char	    fired[PATH_MAX + 1];
	const char *control;
	ssize_t	    n;
	int	    witness;

	if (atomic_load_explicit(&claimed, memory_order_acquire) != 0)
		return 0;
	if (!read_control(prefix, sizeof prefix, fired, sizeof fired))
		return 0;
	(void)snprintf(procfd, sizeof procfd, "/proc/self/fd/%d", fd);
	n = readlink(procfd, target, sizeof target - 1);
	if (n < 0)
		return 0;
	target[n] = '\0';
	if (strncmp(target, prefix, strlen(prefix)) || !has_log_suffix(target))
		return 0;
	if (!atomic_compare_exchange_strong_explicit(
		&claimed, &(int){0}, 1, memory_order_acq_rel, memory_order_acquire))
		return 0;
	control = getenv("HOGAN_WAL_FAULT_CONTROL");
	if (control == NULL || unlink(control) != 0) {
		atomic_store_explicit(&claimed, 2, memory_order_release);
		return 0;
	}
	witness = open(fired, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (witness >= 0) {
		n = write(witness, "wal-sync-eio\n", 13);
		(void)close(witness);
		if (n != 13)
			(void)unlink(fired);
	}
	atomic_store_explicit(&claimed, 2, memory_order_release);
	errno = EIO;
	return 1;
}

int fdatasync(int fd)
{
	if (inject_wal_eio(fd))
		return -1;
	(void)pthread_once(&resolve_once, resolve_sync);
	return real_fdatasync(fd);
}

int fsync(int fd)
{
	if (inject_wal_eio(fd))
		return -1;
	(void)pthread_once(&resolve_once, resolve_sync);
	return real_fsync(fd);
}
