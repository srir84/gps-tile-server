/* unpack.c: takes out what tools/pack.c packed (unpack.h). Both go over the same bytes with the same model, and so always know the same chance that the next
 * bit is a 1; the packed bytes hold only what that leaves open. Everything is worked out in whole numbers: the packer ran on another machine.
 * The model: six contexts (the last 1, 2, 3, 4 and 6 bytes, and the word so far) each remember how often a 1 came next, and the last place
 * that ended with the same bytes says what came there. A weighted sum of all their opinions is the chance, and the weights learn from each bit. */
#include "unpack.h"

#include <stdint.h>
#include <stdlib.h>

#include "sys.h"

#define CONTEXTS 6u
#define VOICES (CONTEXTS + 1u) /* and the place that matched */
#define SLOTS (1u << 20)       /* of each context */
#define PLACES (1u << 16)
#define LONGEST 32u            /* match that makes a difference */

struct model {
    uint16_t seen[CONTEXTS][SLOTS]; /* the chance of a 1 (12 bits), and how many bits it has seen (4); 0 is an even chance */
    uint32_t place[PLACES];         /* where bytes with this hash ended the last time */
    uint16_t hits[LONGEST];         /* how sure a match of this length is, less a half */
    int32_t weight[4u * 256u][VOICES]; /* by how sure the match is and the bits of this byte so far; then by the byte before it */
    int16_t logit[4096];
};

struct coder {
    uint32_t low, high, code;
    const unsigned char *at, *end;
};

/* Reads (tools/pack.c: writes) a bit that is a 1 with a chance of `chance` in 65536. */
static unsigned next_bit(struct coder *c, uint32_t chance, unsigned bit)
{
    const uint32_t middle = c->low + (uint32_t)((uint64_t)(c->high - c->low) * chance >> 16);
#ifndef PACKING
    bit = c->code <= middle;
#endif
    if (bit)
        c->high = middle;
    else
        c->low = middle + 1u;
    while ((c->low ^ c->high) < 1u << 24) {
#ifdef PACKING
        put_byte((unsigned char)(c->high >> 24));
#else
        c->code = c->code << 8 | (c->at < c->end ? *c->at++ : 0u);
#endif
        c->low <<= 8;
        c->high = c->high << 8 | 255u;
    }
    return bit;
}

/* 4096 / (1 + e^(-x / 256)), and model.logit is the other way round. */
static int chance_of(int64_t x)
{
    static const int16_t curve[33] = {1,    2,    3,    6,    10,   16,   27,   45,   73,   120,  194,  310,  488,  747,  1101, 1546, 2047,
                                      2549, 2994, 3348, 3607, 3785, 3901, 3975, 4022, 4050, 4068, 4079, 4085, 4089, 4092, 4093, 4094};
    const int v = x > 2047 ? 4095 : x < -2047 ? 1 : (int)x + 2048;
    return (curve[v / 128] * (128 - v % 128) + curve[v / 128 + 1] * (v % 128) + 64) / 128;
}

/* A part of the way: 5 / fifths of it. */
static int moved(int from, int to, int fifths)
{
    return from + (to - from) * 5 / fifths;
}

static void run_model(struct model *m, struct coder *c, unsigned char *text, size_t n)
{
    static const unsigned char length[CONTEXTS] = {1u, 2u, 3u, 4u, 6u, 0u}; /* 0: the word */
    for (int x = -2047, p = 0; p < 4096; x += x < 2047) {
        for (const int to = x < 2047 ? chance_of(x) : 4095; p <= to; p++)
            m->logit[p] = (int16_t)x;
    }
    for (size_t i = 0u; i < 4u * 256u; i++) {
        for (size_t v = 0u; v < VOICES; v++)
            m->weight[i][v] = 8000;
    }
    uint32_t word = 0u, matched = 0u;
    size_t match = 0u;
    for (size_t at = 0u; at < n; at++) {
        uint16_t *half[CONTEXTS] = {NULL}; /* the slots for these four bits */
        const unsigned foretold = matched > 0u ? text[match] | 256u : 0u;
        int32_t *w2 = m->weight[768u + (at > 0u ? text[at - 1u] : 0u)];
        unsigned byte = 1u; /* its bits so far, behind a 1 */
        for (unsigned left = 8u; left-- > 0u;) {
            if (left % 4u == 3u) {
                for (uint32_t i = 0u; i < CONTEXTS; i++) {
                    uint32_t h = i + 16u * byte + (length[i] == 0u ? word : 0u);
                    for (size_t k = 1u; k <= length[i]; k++)
                        h = (h + (k <= at ? text[at - k] : 0u)) * 0x2f0b4c47u;
                    h *= 0x9e3779b1u;
                    half[i] = &m->seen[i][(h ^ h >> 15) * 0x2c1b3c6du % SLOTS / 16u * 16u];
                }
            }
            const unsigned slot = 1u << (3u - left % 4u) | (byte & ((1u << (3u - left % 4u)) - 1u));
            const unsigned fits = foretold >> (left + 1u) == byte, guess = foretold >> left & 1u;
            uint16_t *hit = &m->hits[matched < LONGEST ? matched : LONGEST - 1u];
            int32_t *w1 = m->weight[(fits == 0u ? 0u : matched < 16u ? 256u : 512u) + byte];
            int voice[VOICES];
            int64_t sum = 0;
            for (size_t i = 0u; i < CONTEXTS; i++) {
                const unsigned v = half[i][slot] ^ 0x8000u;
                voice[i] = v % 16u == 0u ? 0 : m->logit[v / 16u];
            }
            voice[CONTEXTS] = fits == 0u ? 0 : guess != 0u ? m->logit[2048 + *hit / 32u] : -m->logit[2048 + *hit / 32u];
            for (size_t i = 0u; i < VOICES; i++)
                sum += (int64_t)voice[i] * (w1[i] + w2[i]);
            const int chance = chance_of(sum / 65536);
            const unsigned bit = next_bit(c, (uint32_t)chance * 16u + 8u, (uint32_t)text[at] >> left & 1u);
            const int wrong = ((bit != 0u ? 4096 : 0) - chance) * 4;
            for (size_t i = 0u; i < VOICES; i++) {
                const int by = (voice[i] * wrong) / 16384;
                w1[i] += by;
                w2[i] += by;
            }
            for (size_t i = 0u; i < CONTEXTS; i++) {
                const unsigned v = half[i][slot] ^ 0x8000u, count = v % 16u;
                const int now = moved((int)(v / 16u), bit != 0u ? 4095 : 0, (int)count * 5 + 8);
                half[i][slot] = (uint16_t)(((unsigned)now * 16u + count + (count < 7u)) ^ 0x8000u);
            }
            if (fits != 0u) {
                *hit = (uint16_t)moved(*hit, bit == guess ? 65535 : 0, 320);
                matched = bit == guess ? matched : 0u;
            }
            byte = byte * 2u + bit;
        }
        const unsigned char ch = (unsigned char)byte;
        text[at] = ch;
        word = (ch | 32u) - 'a' < 26u || ch - (unsigned)'0' < 10u || ch == '_' || ch == '$' || ch > 127u ? (word + ch) * 0x2f0b4c47u : 0u;
        match++;
        matched += matched > 0u;
        if (at >= 4u) {
            uint32_t h = 0u;
            for (size_t k = 0u; k < 5u; k++)
                h = (h + text[at - k] + 1u) * 0x2f0b4c47u;
            uint32_t *place = &m->place[h / (UINT32_MAX / PLACES + 1u)];
            if (matched == 0u) {
                match = *place;
                while (matched < LONGEST && matched < match && text[match - 1u - matched] == text[at - matched])
                    matched++;
            }
            *place = (uint32_t)at + 1u;
        }
    }
}

#ifndef PACKING
char *unpack(const unsigned char *packed, size_t size, size_t n)
{
    struct coder c = {.high = UINT32_MAX, .at = packed, .end = packed + size};
    struct model *m = sys_calloc(1u, sizeof *m);
    unsigned char *text = sys_calloc(n + 1u, 1u);
    if (m != NULL && text != NULL) {
        for (size_t i = 0u; i < 4u; i++)
            c.code = c.code << 8 | (c.at < c.end ? *c.at++ : 0u);
        run_model(m, &c, text, n);
    } else {
        free(text);
        text = NULL;
    }
    free(m);
    return (char *)text;
}
#endif
