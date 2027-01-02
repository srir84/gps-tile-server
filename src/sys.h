/* sys.h: thin C11/POSIX allocation & I/O seam (step 29). Compiles to zero-overhead static inline
 * pass-throughs in production builds; under -DGPSTILES_FAULT_INJECT (test binaries only), routes
 * through tests/fault/fault_inject.c for deterministic SQLite-style Nth-fault testing. */
#ifndef SYS_H
#define SYS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if (defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200809L) || defined(_DARWIN_C_SOURCE) || defined(_DEFAULT_SOURCE)
#define SYS_HAS_POSIX 1
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#else
#define SYS_HAS_POSIX 0
#endif

/* NOINLINE keeps a function on its own: called from several places it is there once, or it is compiled in another way than its caller.
 * APART is for what is called seldom: on x86-64 what it needs on the stack would make each access of its caller longer, so the programs for Linux
 * are smaller if it isn't compiled into it.
 * SELDOM is for what runs once for a file or a command, and in the modules that the Makefile builds with -Os also for what runs once for a
 * question: as small as it gets instead of fast. SMALL is for what runs once for a question, a level or a block in the modules built with -O2,
 * because its time goes into the loops over points and pixels that it calls; those are HOT, or GCC would make them small as well, also when they
 * only call something SMALL each time. (With -O2, GCC makes these modules a third larger than clang does.)
 * ALWAYS_INLINE is for a function that is to be compiled in several ways, once in each of its callers. */
#if defined(__clang__) || defined(__GNUC__)
#define ALWAYS_INLINE static inline __attribute__((always_inline))
#else
#define ALWAYS_INLINE static inline
#endif
#if defined(__clang__)
#define NOINLINE __attribute__((noinline))
#ifdef GPSTILES_SMALLEST
#define APART __attribute__((noinline))
#else
#define APART
#endif
#define SELDOM __attribute__((minsize))
#if (defined(__OPTIMIZE_SIZE__) && !defined(GPSTILES_SMALLEST)) || defined(GPSTILES_LIB) /* the library has no limit of size */
#define SMALL
#else
#define SMALL __attribute__((minsize))
#endif
#define HOT
#elif defined(__GNUC__)
#define NOINLINE __attribute__((noinline))
#define APART __attribute__((noinline))
#define SELDOM __attribute__((cold))
#define SMALL __attribute__((cold))
#define HOT __attribute__((hot, noinline))
#else
#define NOINLINE
#define APART
#define SELDOM
#define SMALL
#define HOT
#endif

#ifdef GPSTILES_FAULT_INJECT

void *sys_malloc(size_t size);
void *sys_calloc(size_t nmemb, size_t size);
void *sys_realloc(void *ptr, size_t size);
size_t sys_fread(void *ptr, size_t size, size_t nmemb, FILE *stream);
size_t sys_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream);
int sys_fflush(FILE *stream);
int sys_fclose(FILE *stream);
int sys_ferror(FILE *stream);
FILE *sys_tmpfile(void);

#if SYS_HAS_POSIX
char *sys_strdup(const char *s);
int sys_posix_memalign(void **memptr, size_t alignment, size_t size);
ssize_t sys_pread(int fd, void *buf, size_t count, off_t offset);
int sys_fstat(int fd, struct stat *st);
int sys_accept(int listener);
int sys_clock_gettime(clockid_t id, struct timespec *t);
extern int64_t sys_long_ns; /* SERVER_LONG_NS (server.h) */
extern const char *sys_cpu_max; /* CPU_MAX (radix.c) */
static inline int sys_close(int fd)
{
    return close(fd);
}
int sys_fsync(int fd);
int sys_fseeko(FILE *stream, off_t offset, int whence);
int sys_ftruncate(int fd, off_t length);
int sys_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath);
int sys_linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags);
FILE *sys_fdopen(int fd, const char *mode);
int sys_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start_routine)(void *), void *arg);
#endif

#else /* Production builds: zero-overhead direct pass-throughs */

static inline void *sys_malloc(size_t size)
{
    return malloc(size);
}

static inline void *sys_calloc(size_t nmemb, size_t size)
{
    return calloc(nmemb, size);
}

static inline void *sys_realloc(void *ptr, size_t size)
{
    return realloc(ptr, size);
}

static inline size_t sys_fread(void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    return fread(ptr, size, nmemb, stream);
}

static inline size_t sys_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    return fwrite(ptr, size, nmemb, stream);
}

static inline int sys_fflush(FILE *stream)
{
    return fflush(stream);
}

static inline int sys_fclose(FILE *stream)
{
    return fclose(stream);
}

static inline int sys_ferror(FILE *stream)
{
    return ferror(stream);
}

static inline FILE *sys_tmpfile(void)
{
    return tmpfile();
}

#if SYS_HAS_POSIX
static inline char *sys_strdup(const char *s)
{
    return strdup(s);
}

static inline int sys_posix_memalign(void **memptr, size_t alignment, size_t size)
{
    return posix_memalign(memptr, alignment, size);
}

#ifdef GPSTILES_WASM
ssize_t sys_pread(int fd, void *buf, size_t count, off_t offset);
int sys_close(int fd);
#else
static inline ssize_t sys_pread(int fd, void *buf, size_t count, off_t offset)
{
    return pread(fd, buf, count, offset);
}

static inline int sys_fstat(int fd, struct stat *st)
{
    return fstat(fd, st);
}

static inline int sys_close(int fd)
{
    return close(fd);
}

#define sys_accept(listener) accept(listener, NULL, NULL) /* (so that only who needs it includes sys/socket.h) */
#endif

static inline int sys_clock_gettime(clockid_t id, struct timespec *t)
{
    return clock_gettime(id, t);
}

static inline int sys_fsync(int fd)
{
    return fsync(fd);
}

static inline int sys_fseeko(FILE *stream, off_t offset, int whence)
{
    return fseeko(stream, offset, whence);
}

static inline int sys_ftruncate(int fd, off_t length)
{
    return ftruncate(fd, length);
}

static inline int sys_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath)
{
    return renameat(olddirfd, oldpath, newdirfd, newpath);
}
static inline int sys_linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags)
{
    return linkat(olddirfd, oldpath, newdirfd, newpath, flags);
}

static inline FILE *sys_fdopen(int fd, const char *mode)
{
    return fdopen(fd, mode);
}

static inline int sys_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start_routine)(void *),
                                     void *arg)
{
    return pthread_create(thread, attr, start_routine, arg);
}
#endif

#endif /* GPSTILES_FAULT_INJECT */

#endif /* SYS_H */
