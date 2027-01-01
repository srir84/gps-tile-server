/* sweeps.h: what the fault tests share. */
#ifndef SWEEPS_H
#define SWEEPS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

extern uint64_t g_total_sweeps;          /* runs, each with another fault, */
extern uint64_t g_total_faults_injected; /* and the faults in them */

/* Ends the test: what was tried, which call was to fail (and whether all after it), and what went wrong. */
void failf(const char *what, uint64_t n, int sticky, const char *detail);
/* A whole file; the caller frees it. NULL: it can't be read. */
unsigned char *read_stream_all(FILE *f, size_t *len_out);
unsigned char *fi_read_file_bytes(const char *path, size_t *len_out);
void fi_write_file_bytes(const char *path, const unsigned char *buf, size_t len);
/* Removes a folder with files and no folders in it. */
void fi_rm_tree_shallow(const char *dir);
/* Ends the test if a file is in the folder that a command should have removed. */
void fi_assert_no_tmp(const char *dir, const char *label, uint64_t n);
/* Open descriptors. All are counted: the lowest free number alone would hide a leak above it. */
int fi_open_fds(void);

/* fault_values.c: points with values. */
void sweep_values(void);

#endif /* SWEEPS_H */
