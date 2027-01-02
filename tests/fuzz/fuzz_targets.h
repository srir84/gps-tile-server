/* fuzz_targets.h: shared entry points for the 9 libFuzzer targets and the standalone C11 corpus
 * replay driver run in `make check`, `make sanitize`, and `make tsan` (DESIGN §12.9, TESTING §9). */
#ifndef FUZZ_TARGETS_H
#define FUZZ_TARGETS_H

#include <stddef.h>
#include <stdint.h>

int fuzz_for64_one(const uint8_t *data, size_t size);
int fuzz_gpt2_one(const uint8_t *data, size_t size);
int fuzz_wm_one(const uint8_t *data, size_t size);
int fuzz_http_one(const uint8_t *data, size_t size);
int fuzz_import_one(const uint8_t *data, size_t size);
int fuzz_counts_one(const uint8_t *data, size_t size);
int fuzz_manifest_one(const uint8_t *data, size_t size);
int fuzz_zones_one(const uint8_t *data, size_t size);
int fuzz_sidecar_one(const uint8_t *data, size_t size); /* in the browser reader's build only */

uint64_t fuzz_gpt2_verified_hits(void);
uint64_t fuzz_gpt2_by_time_hits(void); /* those with the points in the order of their times, too */
uint64_t fuzz_gpt2_seconds_hits(void); /* those that know their points' seconds */
uint64_t fuzz_gpt2_values_hits(void); /* those whose points have values */
uint64_t fuzz_gpt2_tracks_hits(void); /* and tracks */
uint64_t fuzz_gpt2_said(void); /* how often something was said about what is read next */
uint64_t fuzz_wm_open_hits(void);
uint64_t fuzz_http_ok_hits(void);
uint64_t fuzz_counts_ok_hits(void);
uint64_t fuzz_manifest_ok_hits(void);
uint64_t fuzz_zones_counted_hits(void); /* tables whose numbers were compared */
uint64_t fuzz_zones_answer_hits(void);
size_t fuzz_zones_seed(unsigned k, uint8_t **out);
uint64_t fuzz_sidecar_answers(void); /* that were compared with the files' own */

#endif /* FUZZ_TARGETS_H */
