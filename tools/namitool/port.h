/*
 * The few system calls namitool and pacstrip need, on Linux, macOS and Windows.
 * Paths are UTF-8 everywhere; on Windows they are converted for the wide-character calls.
 */
#ifndef NAMITOOL_PORT_H
#define NAMITOOL_PORT_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>

static wchar_t *
port_wide(const char *s)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	wchar_t *w = malloc((size_t)(n > 0 ? n : 1) * sizeof(*w));

	if (w && n > 0)
		MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
	else if (w)
		w[0] = 0;
	return w;
}

static __attribute__((unused)) FILE *
port_fopen(const char *path, const char *mode)
{
	wchar_t *p = port_wide(path), *m = port_wide(mode);
	FILE *f = p && m ? _wfopen(p, m) : NULL;

	free(p);
	free(m);
	return f;
}

/* argv in UTF-8 (main() gets it in the old code page) */
static __attribute__((unused)) char **
port_args(int *argc, char **argv)
{
	int n = 0;
	wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n);
	char **out;

	if (!w)
		return argv;
	out = calloc((size_t)n + 1, sizeof(*out));
	for (int i = 0; i < n; i++) {
		int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL, NULL);

		out[i] = malloc((size_t)len);
		WideCharToMultiByte(CP_UTF8, 0, w[i], -1, out[i], len, NULL, NULL);
	}
	*argc = n;
	return out;
}

/* map a whole file; writes go to the file. NULL and *size 0 for an empty file, NULL and errno for an error */
static __attribute__((unused)) uint8_t *
port_map(const char *path, int rw, uint64_t *size)
{
	wchar_t *p = port_wide(path);
	HANDLE f = CreateFileW(p, GENERIC_READ | (rw ? GENERIC_WRITE : 0), FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	LARGE_INTEGER li;
	HANDLE m;
	void *v = NULL;

	free(p);
	*size = 0;
	errno = 0;
	if (f == INVALID_HANDLE_VALUE) {
		errno = GetLastError() == ERROR_FILE_NOT_FOUND ? ENOENT : EACCES;
		return NULL;
	}
	if (!GetFileSizeEx(f, &li)) {
		errno = EIO;
	} else if (li.QuadPart) {
		*size = (uint64_t)li.QuadPart;
		m = CreateFileMappingW(f, NULL, rw ? PAGE_READWRITE : PAGE_READONLY, 0, 0, NULL);
		if (m) {
			v = MapViewOfFile(m, rw ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, 0);
			CloseHandle(m);
		}
		if (!v)
			errno = ENOMEM;
	}
	CloseHandle(f);
	return v;
}

static __attribute__((unused)) int
port_unmap(uint8_t *p, uint64_t size, int rw)
{
	int bad = rw && !FlushViewOfFile(p, 0);

	(void)size;
	return UnmapViewOfFile(p) && !bad ? 0 : -1;
}

/* 1: the same file under two names */
static __attribute__((unused)) int
port_same_file(const char *a, const char *b)
{
	wchar_t *wa = port_wide(a), *wb = port_wide(b);
	HANDLE fa = CreateFileW(wa, 0, 7, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	HANDLE fb = CreateFileW(wb, 0, 7, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	BY_HANDLE_FILE_INFORMATION ia, ib;
	int same = fa != INVALID_HANDLE_VALUE && fb != INVALID_HANDLE_VALUE && GetFileInformationByHandle(fa, &ia) &&
	    GetFileInformationByHandle(fb, &ib) && ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
	    ia.nFileIndexHigh == ib.nFileIndexHigh && ia.nFileIndexLow == ib.nFileIndexLow;

	if (fa != INVALID_HANDLE_VALUE)
		CloseHandle(fa);
	if (fb != INVALID_HANDLE_VALUE)
		CloseHandle(fb);
	free(wa);
	free(wb);
	return same;
}

#define port_fseek(f, off) _fseeki64(f, (long long)(off), SEEK_SET)

typedef HANDLE port_thread;
struct port_start { void (*fn)(void *); void *arg; };
static DWORD WINAPI
port_run(LPVOID a)
{
	struct port_start s = *(struct port_start *)a;

	free(a);
	s.fn(s.arg);
	return 0;
}
static __attribute__((unused)) int
port_spawn(port_thread *t, void (*fn)(void *), void *arg)
{
	struct port_start *s = malloc(sizeof(*s));

	if (!s)
		return -1;
	s->fn = fn;
	s->arg = arg;
	*t = CreateThread(NULL, 0, port_run, s, 0, NULL);
	return *t ? 0 : -1;
}
static __attribute__((unused)) void
port_join(port_thread t)
{
	WaitForSingleObject(t, INFINITE);
	CloseHandle(t);
}
static __attribute__((unused)) int
port_cpus(void)
{
	SYSTEM_INFO si;

	GetSystemInfo(&si);
	return (int)si.dwNumberOfProcessors;
}

#else /* POSIX */

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#define port_fopen(path, mode) fopen(path, mode)
#define port_fseek(f, off) fseeko(f, (off_t)(off), SEEK_SET)

static __attribute__((unused)) char **
port_args(int *argc, char **argv)
{
	(void)argc;
	return argv;
}

static __attribute__((unused)) uint8_t *
port_map(const char *path, int rw, uint64_t *size)
{
	struct stat st;
	int fd = open(path, rw ? O_RDWR : O_RDONLY);
	void *p;

	*size = 0;
	if (fd < 0)
		return NULL;
	if (fstat(fd, &st) != 0) {
		close(fd);
		return NULL;
	}
	errno = 0;
	if (st.st_size == 0) {
		close(fd);
		return NULL;
	}
	p = mmap(NULL, (size_t)st.st_size, rw ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED)
		return NULL;
	*size = (uint64_t)st.st_size;
	return p;
}

static __attribute__((unused)) int
port_unmap(uint8_t *p, uint64_t size, int rw)
{
	(void)rw; /* the page cache holds the writes: no msync, every later reader sees them */
	return munmap(p, size);
}

static __attribute__((unused)) int
port_same_file(const char *a, const char *b)
{
	struct stat x, y;

	return stat(a, &x) == 0 && stat(b, &y) == 0 && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

typedef pthread_t port_thread;
struct port_start { void (*fn)(void *); void *arg; };
static void *
port_run(void *a)
{
	struct port_start s = *(struct port_start *)a;

	free(a);
	s.fn(s.arg);
	return NULL;
}
static __attribute__((unused)) int
port_spawn(port_thread *t, void (*fn)(void *), void *arg)
{
	struct port_start *s = malloc(sizeof(*s));

	if (!s)
		return -1;
	s->fn = fn;
	s->arg = arg;
	return pthread_create(t, NULL, port_run, s);
}
static __attribute__((unused)) void
port_join(port_thread t)
{
	pthread_join(t, NULL);
}
static __attribute__((unused)) int
port_cpus(void)
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);

	return n > 0 ? (int)n : 1;
}
#endif

/* run fn(i) for i in 0..n-1 on every processor; fn must not depend on the order */
struct port_pool {
	void (*fn)(uint64_t, void *);
	void *ctx;
	uint64_t n, next;
};
static __attribute__((unused)) void
port_worker(void *a)
{
	struct port_pool *p = a;

	for (;;) {
		uint64_t i = __atomic_fetch_add(&p->next, 1, __ATOMIC_RELAXED);

		if (i >= p->n)
			return;
		p->fn(i, p->ctx);
	}
}
static __attribute__((unused)) void
port_parallel(uint64_t n, void (*fn)(uint64_t, void *), void *ctx)
{
	struct port_pool p = { fn, ctx, n, 0 };
	port_thread t[64];
	int want = port_cpus(), started = 0;

	if (want > 64)
		want = 64;
	while (started < want - 1 && (uint64_t)started + 1 < n && port_spawn(&t[started], port_worker, &p) == 0)
		started++;
	port_worker(&p);
	while (started > 0)
		port_join(t[--started]);
}

#endif
