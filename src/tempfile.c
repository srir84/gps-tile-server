/* tempfile.c: temporary files that don't outlive the program (tempfile.h). */
#define _POSIX_C_SOURCE 200809L
#include "tempfile.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "sys.h"

/* The files made last, more than any command has at one time: a manifest's 65 files, and for 64 sets of zones a table of each. One that has been
 * renamed or removed since stays in the list: no other file gets such a name. */
enum { TEMP_MAX = 4352 };
struct temp {
    int dir_fd;
    char name[256];
};
static _Atomic(struct temp *) temps; /* made with the first file, for most commands make none */
static volatile sig_atomic_t temps_made;

static const int fatal_signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT};

static void on_fatal_signal(int sig)
{
    const int kept = errno; /* the interrupted code may be about to read it */
    const struct temp *const t = temps;
    for (int i = 0; i < temps_made && i < TEMP_MAX; i++)
        unlinkat(t[i].dir_fd, t[i].name, 0); /* unlinkat, signal, raise and _exit are async-signal-safe (POSIX.1-2008) */
    if (getpid() == 1)
        _exit(128 + sig);       /* Linux PID 1 ignores SIG_DFL; terminate cleanly on container stop */
    signal(sig, SIG_DFL);
    raise(sig);                 /* delivered once this handler returns: die as the signal intended */
    errno = kept;
}

void temp_handle_signals(void)
{
    static int installed;
    if (installed)
        return;
    struct sigaction action, old;
    memset(&action, 0, sizeof action);
    action.sa_handler = on_fatal_signal;
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < sizeof fatal_signals / sizeof fatal_signals[0]; i++) {
        if (sigaction(fatal_signals[i], NULL, &old) == 0 && old.sa_handler != SIG_IGN)
            sigaction(fatal_signals[i], &action, NULL);
    }
    signal(SIGXFSZ, SIG_IGN); /* a file-size limit then fails the write (EFBIG): normal cleanup */
    installed = 1;
}

void temp_hold_signals(sigset_t *before)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    for (size_t i = 0; i < sizeof fatal_signals / sizeof fatal_signals[0]; i++)
        sigaddset(&set, fatal_signals[i]);
    pthread_sigmask(SIG_BLOCK, &set, before);
}

int temp_create(int dir_fd, const char *name, char *random)
{
    static const char alphabet[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    static uint64_t counter;
    struct timespec now = {0, 0}, since_boot = {0, 0};
    clock_gettime(CLOCK_REALTIME, &now);
    clock_gettime(CLOCK_MONOTONIC, &since_boot);
    uint64_t rng = (uint64_t)now.tv_sec ^ ((uint64_t)now.tv_nsec << 17) ^ ((uint64_t)since_boot.tv_nsec << 31) ^
                   ((uint64_t)getpid() * UINT64_C(0x9E3779B97F4A7C15)) ^ (++counter * UINT64_C(0xBF58476D1CE4E5B9));
    if (temps == NULL && (temps = sys_calloc(TEMP_MAX, sizeof *temps)) == NULL)
        return -1;
    struct temp *const t = temps;
    const int slot = temps_made;
    const size_t length = strlen(name);
    int fd = -1;
    for (int attempt = 0; attempt < 128; attempt++) {
        for (int k = 0; k < 6; k++) {
            rng += UINT64_C(0x9E3779B97F4A7C15);
            uint64_t z = rng;
            z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
            z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
            z ^= z >> 31;
            random[k] = alphabet[z % 62];
        }
        /* In the list before it exists, so that no signal can come in between. A longer name is a path from --tmp, whose
         * file loses its name at once. */
        if (length < sizeof t->name) {
            t[slot % TEMP_MAX].dir_fd = dir_fd;
            memcpy(t[slot % TEMP_MAX].name, name, length + 1u);
            temps_made = slot + 1;
        }
        fd = openat(dir_fd, name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0)
            return fd;
        temps_made = slot;
        if (errno != EEXIST)
            break;
    }
    return -1;
}
