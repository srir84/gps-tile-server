/* Unit test entry point: runs every suite in suites.h and prints one summary line. */
#include "check.h"
#include "suites.h"
#include "threadctx.h"

int main(void)
{
    int status = check_init();
    if (status != 0)
        return status;

    check_suite(threadctx_cases, threadctx_cases_count); /* first: its threads race to make the key */
    if (threadctx_hold() != 0) /* or the library's last drop would forget this thread's context, which other suites made */
        return 1;
    check_suite(runner_cases, runner_cases_count);
    check_suite(geo_cases, geo_cases_count);
    check_suite(import_cases, import_cases_count);
    check_suite(build_cases, build_cases_count);
    check_suite(tilefile_cases, tilefile_cases_count);
    check_suite(render_cases, render_cases_count);
    check_suite(area_cases, area_cases_count);
    check_suite(for64_cases, for64_cases_count);
    check_suite(cache_cases, cache_cases_count);
    check_suite(radix_cases, radix_cases_count);
    check_suite(gpt2_cases, gpt2_cases_count);
    check_suite(wm_cases, wm_cases_count);
    check_suite(timeorder_cases, timeorder_cases_count);
    check_suite(zones_cases, zones_cases_count);
    check_suite(seconds_cases, seconds_cases_count);
    check_suite(values_cases, values_cases_count);
    check_suite(import_values_cases, import_values_cases_count);
    check_suite(ahead_cases, ahead_cases_count);
    check_suite(server_cases, server_cases_count);
    check_suite(verify_cases, verify_cases_count);
    check_suite(format_golden_cases, format_golden_cases_count);
    check_suite(countswire_cases, countswire_cases_count);
    check_suite(mapstats_cases, mapstats_cases_count);
    check_suite(manifest_cases, manifest_cases_count);
    check_suite(lib_cases, lib_cases_count);
    return check_report("unit");
}
