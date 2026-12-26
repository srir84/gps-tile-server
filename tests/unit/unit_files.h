/* unit_files.h: files that several unit tests make (tests/unit/unit_files.c). */
#ifndef UNIT_FILES_H
#define UNIT_FILES_H

#include <stddef.h>
#include <stdint.h>

struct pt_rec {
    uint64_t code;
    int64_t ts;
};

/* Builds a timed .gpt2; with has_grid, one for a manifest. Returns 0, or -1 and leaves no file. */
int build_epoch_gpt2_file(const char *path, const struct pt_rec *pts, size_t n, int has_grid, int64_t anchor, uint32_t step,
                          int has_slot, int64_t slot, uint64_t pyr_thresh);
/* The same, and the file knows the points' seconds, too (dense tiles from 4,096 points on). */
int build_seconds_file(const char *path, const struct pt_rec *pts, size_t n, int has_grid, int64_t anchor, uint32_t step);
/* Builds a timed .gpt2 that has its points once more in the order of times. Returns 0 or -1. */
int build_by_time_file(const char *path, const struct pt_rec *pts, size_t n, uint32_t step);
/* Builds a file without times: a .gpt (version 1) or a .gpt2 (2). Returns 0 or -1. */
int build_plain_file(const char *path, const struct pt_rec *pts, size_t n, int version);
/* Removes a folder and the files in it. */
void rm_tree_shallow(const char *dir);

#endif
