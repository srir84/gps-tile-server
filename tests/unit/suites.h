/* suites.h: every unit-test suite. Each step adds its module's suite here and in main.c. */
#ifndef SUITES_H
#define SUITES_H

#include "check.h"

extern const struct check_case runner_cases[];
extern const size_t runner_cases_count;
extern const struct check_case threadctx_cases[];
extern const size_t threadctx_cases_count;
extern const struct check_case geo_cases[];
extern const size_t geo_cases_count;
extern const struct check_case import_cases[];
extern const size_t import_cases_count;
extern const struct check_case build_cases[];
extern const size_t build_cases_count;
extern const struct check_case tilefile_cases[];
extern const size_t tilefile_cases_count;
extern const struct check_case render_cases[];
extern const size_t render_cases_count;
extern const struct check_case area_cases[];
extern const size_t area_cases_count;
extern const struct check_case for64_cases[];
extern const size_t for64_cases_count;
extern const struct check_case cache_cases[];
extern const size_t cache_cases_count;
extern const struct check_case radix_cases[];
extern const size_t radix_cases_count;
extern const struct check_case gpt2_cases[];
extern const size_t gpt2_cases_count;
extern const struct check_case wm_cases[];
extern const size_t wm_cases_count;
extern const struct check_case timeorder_cases[];
extern const size_t timeorder_cases_count;
extern const struct check_case zones_cases[];
extern const struct check_case seconds_cases[];
extern const struct check_case values_cases[];
extern const struct check_case import_values_cases[];
extern const size_t zones_cases_count;
extern const size_t seconds_cases_count;
extern const size_t values_cases_count;
extern const size_t import_values_cases_count;
extern const struct check_case ahead_cases[];
extern const size_t ahead_cases_count;
extern const struct check_case server_cases[];
extern const size_t server_cases_count;
extern const struct check_case verify_cases[];
extern const size_t verify_cases_count;
extern const struct check_case format_golden_cases[];
extern const size_t format_golden_cases_count;
extern const struct check_case countswire_cases[];
extern const size_t countswire_cases_count;
extern const struct check_case mapstats_cases[];
extern const size_t mapstats_cases_count;
extern const struct check_case manifest_cases[];
extern const size_t manifest_cases_count;
extern const struct check_case lib_cases[];
extern const size_t lib_cases_count;

#endif
