/* lib.h: what src/arrow.c needs to know of a scan (src/lib.c). */
#ifndef LIB_H
#define LIB_H

#include <stdint.h>

#include "../include/gpstiles.h"
#include "columns.h"

/* The time step of the scan's dataset in seconds; 0 if its points have no times. */
uint32_t lib_time_step(const gpstiles_scan *scan);

/* The columns of values that the scan's dataset has, or NULL. They stay for as long as the scan does. */
const struct columns *lib_columns(const gpstiles_scan *scan);

/* *most = no more rows than this come from this handle: 0 is its end. Or returns the error that has ended the scan. */
int lib_rows_left(const gpstiles_scan *scan, uint64_t *most, gpstiles_error *err);

/* Ends the scan for all handles, because there is no memory for its rows. Returns the error that counts, as a scan does. */
int lib_scan_no_memory(gpstiles_scan *scan, gpstiles_error *err);

#endif
