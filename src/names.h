/* names.h: gives different texts the numbers 1, 2, 3 and so on, in the order in which they come: a category's names while rows are read. */
#ifndef NAMES_H
#define NAMES_H

#include <stddef.h>
#include <stdint.h>

struct names {
    uint32_t count;           /* texts so far, */
    const unsigned char **at; /* [count] each with its size in front as a LEB128, as struct column has them */
    uint32_t *slot, slots;    /* a hash table of their numbers, 0 where none is; a power of two, at least twice as many as there are texts */
    unsigned char *block;     /* memory for texts, used up to here; its first bytes say where the block before it is */
    size_t used;
};

/* The number of a text of 1 to COLUMN_TEXT bytes: a new one if it hasn't come yet. 0: no memory. *n begins with zeros. */
uint32_t names_number(struct names *n, const char *text, size_t size);
void names_free(struct names *n);

#endif
