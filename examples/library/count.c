/* count.c: asks a .gpt2 or .gpsm file from a C program (step 43): how many points are in a box and a time window, when they
 * came, and which are the first of them.
 *
 *   make lib
 *   cc -std=c11 -Iinclude -o count examples/library/count.c build/lib/libgpstiles.a -lz -lm -lpthread
 *   ./count build/demo/synthetic-flights.gpt2 -10 35 30 60      (made by `make demo-build`) */
#include <gpstiles.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static int failed(const gpstiles_error *err)
{
    fprintf(stderr, "count: %s\n", err->message);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 6) {
        fputs("usage: count FILE.gpt2|.gpsm WEST SOUTH EAST NORTH\n", stderr);
        return 2;
    }
    gpstiles_dataset *ds;
    gpstiles_error err;
    if (gpstiles_open(argv[1], NULL, &ds, &err) != GPSTILES_OK)
        return failed(&err);
    gpstiles_info info = {.struct_size = sizeof info};
    if (gpstiles_get_info(ds, &info, &err) != GPSTILES_OK)
        return failed(&err);
    printf("%s: %" PRIu64 " points\n", argv[1], info.points);

    gpstiles_where where = {.struct_size = sizeof where, .use = GPSTILES_WHERE_BBOX};
    where.west = strtod(argv[2], NULL);
    where.south = strtod(argv[3], NULL);
    where.east = strtod(argv[4], NULL);
    where.north = strtod(argv[5], NULL);
    uint64_t n;
    if (gpstiles_count(ds, &where, &n, &err) != GPSTILES_OK)
        return failed(&err);
    printf("in the box: %" PRIu64 "\n", n);

    if (info.has_time) {
        const double share[] = {0.5, 0.9};
        int64_t time[2];
        if (gpstiles_time_quantiles(ds, &where, share, 2, time, &n, &err) != GPSTILES_OK)
            return failed(&err);
        if (n > 0)
            printf("half of them came until %" PRId64 ", 90%% until %" PRId64 "\n", time[0], time[1]);
    }

    gpstiles_scan *scan;
    if (gpstiles_scan_open(ds, &where, &scan, NULL, &err) != GPSTILES_OK)
        return failed(&err);
    double lon[5], lat[5];
    gpstiles_batch batch = {.struct_size = sizeof batch, .capacity = 5, .lon = lon, .lat = lat};
    if (gpstiles_scan_next(scan, &batch, &err) < 0)
        return failed(&err);
    for (uint32_t i = 0; i < batch.rows; i++)
        printf("  %.6f %.6f\n", lon[i], lat[i]);
    gpstiles_scan_close(scan);
    gpstiles_close(ds);
    return 0;
}
