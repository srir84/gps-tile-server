/* bits.h: counting the bits of a word. The loops that do it are written once, with `hw` saying whether the processor has an instruction for it, and compiled
 * for both cases where only the program itself can find out (wm_has_hw_popcnt()). */
#ifndef BITS_H
#define BITS_H

#include <stdint.h>

/* Not every processor of this kind has the instruction (POPCNT), so the program asks the one that it runs on. */
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__POPCNT__)
#define ASKS_FOR_POPCNT 1
#define WITH_POPCNT __attribute__((target("popcnt")))
#else
#define ASKS_FOR_POPCNT 0
#define WITH_POPCNT
#endif

uint32_t wm_popcount64_sw(uint64_t x);

#if ASKS_FOR_POPCNT || defined(__aarch64__) || defined(__POPCNT__) || defined(__wasm__)
#define HAS_POPCNT 1 /* what a loop is compiled for, unless the program asks */
#define COUNT_BITS(x, hw) ((hw) ? (uint32_t)__builtin_popcountll(x) : wm_popcount64_sw(x))
#else
#define HAS_POPCNT 0
#define COUNT_BITS(x, hw) ((void)(hw), wm_popcount64_sw(x))
#endif

#endif
