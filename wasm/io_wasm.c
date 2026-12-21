/* io_wasm.c: synchronous WebAssembly pread/close bridge for gpstiles (step 36).
 * Implements src/sys.h's sys_pread()/sys_close() over the JS host import gps_read()
 * without Asyncify or Emscripten FILESYSTEM support. */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "sys.h"

/* Provided by wasm/io_library.js -> Module.gpsRead(handle, ptr, len, off).
 * Returns bytes read [0..len], or negative POSIX errno (e.g. -EIO = -5) on error/mutation. */
extern int32_t gps_read(int32_t handle, uint32_t ptr, uint32_t len, uint64_t off);

ssize_t sys_pread(int fd, void *buf, size_t count, off_t offset)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    if (count == 0u)
        return 0;
    if (buf == NULL) {
        errno = EFAULT;
        return -1;
    }
    size_t req = count;
    if (req > (size_t)INT32_MAX)
        req = (size_t)INT32_MAX;
    int32_t got = gps_read((int32_t)fd, (uint32_t)(uintptr_t)buf, (uint32_t)req, (uint64_t)offset);
    if (got < 0) {
        int err = (got == INT32_MIN) ? EIO : -got;
        errno = (err > 0) ? err : EIO;
        return -1;
    }
    if ((size_t)got > req) {
        errno = EIO;
        return -1;
    }
    return (ssize_t)got;
}

int sys_close(int fd)
{
    /* Host JS owns file/OPFS handles explicitly; C never closes them via libc/WASI. */
    (void)fd;
    return 0;
}
