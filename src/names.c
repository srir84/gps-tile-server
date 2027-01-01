/* names.c: a hash table of texts (names.h). */
#include "names.h"

#include <stdlib.h>
#include <string.h>

#include "columns.h"
#include "gpt2.h"
#include "sys.h"

#define BLOCK 65536u
#define FIRST_SLOTS 256u

static uint32_t mix(const char *s, size_t n)
{
    uint64_t h = UINT64_C(0xCBF29CE484222325);
    for (size_t i = 0u; i < n; i++)
        h = (h ^ (unsigned char)s[i]) * UINT64_C(0x100000001B3);
    return (uint32_t)(h ^ h >> 32);
}

static const char *text_at(const struct names *n, uint32_t number, size_t *size)
{
    const struct column c = {.name_at = n->at};
    return column_text(&c, number, size);
}

/* The place of a text, or the free one where it belongs. */
static uint32_t *find(const struct names *n, const char *text, size_t size)
{
    uint32_t i = mix(text, size) & (n->slots - 1u);
    for (; n->slot[i] != 0u; i = (i + 1u) & (n->slots - 1u)) {
        size_t have = 0u;
        const char *const t = text_at(n, n->slot[i], &have);
        if (have == size && memcmp(t, text, size) == 0)
            break;
    }
    return &n->slot[i];
}

static int grow(struct names *n)
{
    const uint32_t slots = n->slots != 0u ? 2u * n->slots : FIRST_SLOTS;
    const unsigned char **const at = sys_realloc(n->at, slots / 2u * sizeof *at);
    if (at == NULL)
        return -1;
    n->at = at;
    uint32_t *const slot = sys_calloc(slots, sizeof *slot);
    if (slot == NULL)
        return -1;
    free(n->slot);
    n->slot = slot;
    n->slots = slots;
    for (uint32_t i = 1u; i <= n->count; i++) {
        size_t size = 0u;
        const char *const t = text_at(n, i, &size);
        *find(n, t, size) = i;
    }
    return 0;
}

uint32_t names_number(struct names *n, const char *text, size_t size)
{
    uint32_t *place = n->slots != 0u ? find(n, text, size) : NULL;
    if (place != NULL && *place != 0u)
        return *place;
    if (2u * (n->count + 1u) > n->slots) {
        if (grow(n) != 0)
            return 0u;
        place = find(n, text, size);
    }
    if (n->block == NULL || BLOCK - n->used < size + 2u) {
        unsigned char *const block = sys_malloc(BLOCK);
        if (block == NULL)
            return 0u;
        memcpy(block, &n->block, sizeof n->block);
        n->block = block;
        n->used = sizeof n->block;
    }
    unsigned char *const to = n->block + n->used;
    const size_t head = gpt2_encode_leb128(size, to);
    memcpy(to + head, text, size);
    n->used += head + size;
    n->at[n->count++] = to;
    return *place = n->count;
}

void names_free(struct names *n)
{
    while (n->block != NULL) {
        unsigned char *before = NULL;
        memcpy(&before, n->block, sizeof before);
        free(n->block);
        n->block = before;
    }
    free(n->at);
    free(n->slot);
    memset(n, 0, sizeof *n);
}
