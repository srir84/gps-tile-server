/* unpack.c: takes out what tools/pack.c packed (unpack.h). Both go over the same bytes with the same model, and so always know the same chance that the next
 * bit is a 1; the packed bytes hold only what that leaves open. Everything is worked out in whole numbers: the packer ran on another machine.
 * The model: nine contexts (`made_of`) each remember how often a 1 came next, and which byte came last and how many times in a row. The last place
 * that ended with the same bytes says what came there. Three weighted sums of all these opinions, each with weights of its own, and a weighted sum of the
 * three give the chance, and all weights learn from each bit. In the end it is corrected by how often such a chance was right. */
#include "unpack.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "sys.h"

#define CONTEXTS 9u
#define FORETOLD (CONTEXTS + 1u) /* bytes: the last one of each context, and the one behind the place that matched */
#define VOICES (CONTEXTS + FORETOLD + 1u) /* the last one always says the same. And 20 can be added up four at a time, without any left over */
#define SLOTS (1u << 20) /* of each context */
#define LASTS (1u << 18)
#define PLACES (1u << 16)
#define SUMS 3u
#define LONGEST 32u            /* match that makes a difference */
#define KNOTS 33u              /* chances at which the last correction is known */

struct model {
    uint16_t seen[CONTEXTS][SLOTS]; /* the chance of a 1 (12 bits), and how many bits it has seen (4); 0 is an even chance. The first of 16 says whose they are */
    uint16_t last[CONTEXTS][LASTS]; /* the byte that came last, and how many times in a row (4 bits) */
    uint32_t place[PLACES];         /* where bytes with this hash ended the last time */
    uint16_t sure[FORETOLD][LONGEST]; /* how sure a byte is that came so many times in a row, or behind a match of this length; less a half */
    int32_t weight[4u * 256u + 65536u][VOICES]; /* by how sure the match is and the bits of this byte so far; by the byte before it; and by the two before it */
    int32_t sum_weight[3u * 256u][SUMS];        /* as the first of these */
    int16_t logit[4096];
    uint16_t right[65536][KNOTS]; /* the last correction, by the byte before and the bits so far */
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

/* A part of the way: so many 65536ths of it. */
ALWAYS_INLINE int moved(int from, int to, int part)
{
    return from + (int)((int64_t)(to - from) * part / 65536);
}

static int is_word(unsigned char ch)
{
    return (ch | 32u) - 'a' < 26u || ch - (unsigned)'0' < 10u || ch == '_' || ch == '$' || ch > 127u;
}

/* Is the byte (with a 1 before its bits) right up to here? */
ALWAYS_INLINE int fits(unsigned foretold, unsigned left, unsigned byte)
{
    return foretold >> (left + 1u) == byte;
}

static void run_model(struct model *m, struct coder *c, unsigned char *text, size_t n)
{
    /* so many bytes before this one, and: the word so far, the one before it, the signs since a word, the byte behind the match */
    enum { WORD = 8, BEFORE = 16, SIGNS = 32, MATCH = 64 };
    static const uint16_t pace[8] = {56174, 32768, 23130, 17873, 14564, 12288, 10627, 9362}; /* of a chance that has seen so many bits; from 7 on it stays the last */
    static const unsigned char made_of[CONTEXTS] = {1u | WORD, 2u, 3u, 4u, 1u | WORD | SIGNS, WORD, 1u | BEFORE, SIGNS, 1u | MATCH};
    for (int x = -2047, p = 0; p < 4096; x += x < 2047) {
        for (const int to = x < 2047 ? chance_of(x) : 4095; p <= to; p++)
            m->logit[p] = (int16_t)x;
    }
    for (size_t i = 0u; i < 4u * 256u + 65536u; i++) {
        for (size_t v = 0u; v < VOICES; v++)
            m->weight[i][v] = v < CONTEXTS || v == VOICES - 2u ? 10800 : v == VOICES - 1u ? 0 : 5400;
    }
    for (size_t i = 0u; i < 3u * 256u * SUMS; i++)
        m->sum_weight[i / SUMS][i % SUMS] = 65536 / (int)SUMS;
    for (size_t i = 0u; i < 65536u * KNOTS; i++)
        m->right[i / KNOTS][i % KNOTS] = (uint16_t)(chance_of(((int)(i % KNOTS) - 16) * 128) * 16);
    uint32_t word = 0u, before = 0u, signs = 0u, matched = 0u;
    size_t match = 0u;
    for (size_t at = 0u; at < n; at++) {
        uint16_t *half[CONTEXTS] = {NULL}, *last[CONTEXTS] = {NULL}, *sure[FORETOLD]; /* the slots for these four bits; the last byte */
        unsigned foretold[FORETOLD];                                                  /* 0: none */
        const unsigned one = at > 0u ? text[at - 1u] : 0u, two = one | (at > 1u ? text[at - 2u] * 256u : 0u);
        foretold[CONTEXTS] = matched > 0u ? text[match] | 256u : 0u;
        sure[CONTEXTS] = &m->sure[CONTEXTS][matched < LONGEST ? matched : LONGEST - 1u];
        unsigned byte = 1u; /* its bits so far, behind a 1 */
        for (unsigned left = 8u; left-- > 0u;) {
            for (uint32_t i = 0u; i < CONTEXTS && left % 4u == 3u; i++) {
                const unsigned what = made_of[i];
                uint32_t h = i + 16u * byte;
                h = (h + (what & WORD ? word : 0u)) * 0x2f0b4c47u;
                h = (h + (what & BEFORE ? before : 0u)) * 0x2f0b4c47u;
                h = (h + (what & SIGNS ? signs : 0u)) * 0x2f0b4c47u;
                h = (h + (what & MATCH ? (foretold[CONTEXTS] & 255u) + (matched > 15u ? 512u : matched > 0u ? 256u : 0u) : 0u)) * 0x2f0b4c47u;
                for (size_t k = 1u; k <= what % WORD; k++)
                    h = (h + (k <= at ? text[at - k] : 0u)) * 0x2f0b4c47u;
                h *= 0x9e3779b1u;
                h = (h ^ h >> 15) * 0x2c1b3c6du;
                half[i] = &m->seen[i][h % SLOTS / 16u * 16u];
                if (half[i][0] != (h >> 20 | 1u)) { /* another context was here: this one begins anew */
                    memset(half[i], 0, 16u * sizeof *half[i]);
                    half[i][0] = (uint16_t)(h >> 20 | 1u);
                }
                if (left == 7u) {
                    last[i] = &m->last[i][h / (UINT32_MAX / LASTS + 1u)];
                    foretold[i] = *last[i] != 0u ? *last[i] / 256u | 256u : 0u;
                    sure[i] = &m->sure[i][*last[i] % 16u];
                }
            }
            const unsigned slot = 1u << (3u - left % 4u) | (byte & ((1u << (3u - left % 4u)) - 1u));
            const unsigned how = (!fits(foretold[CONTEXTS], left, byte) ? 0u : matched < 16u ? 256u : 512u) + byte;
            int32_t *const weight[SUMS] = {m->weight[how], m->weight[768u + one], m->weight[1024u + two]}, *const sum_weight = m->sum_weight[how];
            int voice[VOICES], sum[SUMS];
            for (size_t i = 0u; i < CONTEXTS; i++) {
                const unsigned v = half[i][slot] ^ 0x8000u;
                voice[i] = v % 16u == 0u ? 0 : m->logit[v / 16u];
            }
            for (size_t i = 0u; i < FORETOLD; i++) {
                const int x = fits(foretold[i], left, byte) ? m->logit[2048 + *sure[i] / 32u] : 0;
                voice[CONTEXTS + i] = foretold[i] >> left & 1u ? x : -x;
            }
            voice[VOICES - 1u] = 256;
            int64_t all = 0;
            for (size_t k = 0u; k < SUMS; k++) {
                int64_t s = 0;
                for (size_t i = 0u; i < VOICES; i++)
                    s += (int64_t)voice[i] * weight[k][i];
                s /= 65536;
                sum[k] = s > 2047 ? 2047 : s < -2047 ? -2047 : (int)s;
                all += (int64_t)sum[k] * sum_weight[k];
            }
            all /= 65536;
            const int chance = chance_of(all), from = all > 2047 ? 4095 : all < -2047 ? 1 : (int)all + 2048;
            uint16_t *const right = m->right[one * 256u + byte] + from / 128;
            const uint32_t late = ((uint32_t)right[0] * (128u - (uint32_t)from % 128u) + (uint32_t)right[1] * ((uint32_t)from % 128u)) / 128u;
            const uint32_t end = ((uint32_t)chance * 16u + 8u + late) / 2u;
            const unsigned bit = next_bit(c, end < 8u ? 8u : end > 65528u ? 65528u : end, (uint32_t)text[at] >> left & 1u);
            for (size_t k = 0u; k < SUMS; k++) {
                const int wrong = (bit != 0u ? 4096 : 0) - chance_of(sum[k]);
                for (size_t i = 0u; i < VOICES; i++)
                    weight[k][i] += voice[i] * wrong / 2048;
                sum_weight[k] += sum[k] * ((bit != 0u ? 4096 : 0) - chance) / 16384;
            }
            for (size_t i = 0u; i < CONTEXTS; i++) {
                const unsigned v = half[i][slot] ^ 0x8000u, count = v % 16u;
                const int now = moved((int)(v / 16u), bit != 0u ? 4095 : 0, pace[count]);
                half[i][slot] = (uint16_t)(((unsigned)now * 16u + count + (count < 7u)) ^ 0x8000u);
            }
            for (size_t i = 0u; i < FORETOLD; i++) {
                if (fits(foretold[i], left, byte))
                    *sure[i] = (uint16_t)moved(*sure[i], bit == (foretold[i] >> left & 1u) ? 65535 : 0, 1024);
            }
            right[from % 128 / 64] = (uint16_t)moved(right[from % 128 / 64], bit != 0u ? 65535 : 0, 1311);
            byte = byte * 2u + bit;
        }
        const unsigned char ch = (unsigned char)byte;
        text[at] = ch;
        for (size_t i = 0u; i < CONTEXTS; i++)
            *last[i] = (uint16_t)(foretold[i] == byte ? *last[i] + (*last[i] % 16u < 15u ? 1u : 0u) : ch * 256u + 1u);
        if (is_word(ch)) {
            word = (word + ch) * 0x2f0b4c47u;
        } else {
            before = word != 0u ? word : before;
            signs = ((word != 0u ? 0u : signs) + ch) * 0x2f0b4c47u;
            word = 0u;
        }
        matched = matched > 0u && foretold[CONTEXTS] == byte ? matched + 1u : 0u;
        match++;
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
