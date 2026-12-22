/* tempfile.h: files with a random name beside the file they are to become, removed if the program is stopped by Ctrl-C, kill
 * or a closed terminal (step 41). */
#ifndef TEMPFILE_H
#define TEMPFILE_H

#include <signal.h>

/* From now on SIGINT, SIGTERM, SIGHUP and SIGQUIT remove what temp_create() made before they end the program. One that was
 * ignored when it started stays ignored: `nohup gpstiles build ...` must survive a closed terminal, as any program would. */
void temp_handle_signals(void);

/* Creates a file in dir_fd that only its owner can read or write. `random` points at six characters inside `name`, which
 * become random ones. Returns a descriptor, or -1 with errno. */
int temp_create(int dir_fd, const char *name, char *random);

/* Keeps these signals (and SIGPIPE) from this thread and the threads it makes, for steps that must not be cut apart. They
 * arrive when the caller sets the mask `before` again. */
void temp_hold_signals(sigset_t *before);

#endif
