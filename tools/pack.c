/* pack.c: packs what it reads for src/unpack.c, and writes the bytes as text for a C array (tools/embed.sh, step 48). */
#include <stdio.h>

static size_t written;

static void put_byte(unsigned char b)
{
    printf("%s0x%02x,", written++ % 16u == 0u ? "\n    " : "", b);
}

#define PACKING
#include "../src/unpack.c"

int main(void)
{
    static unsigned char text[1u << 24];
    static struct model m;
    struct coder c = {.high = UINT32_MAX};
    const size_t n = fread(text, 1u, sizeof text, stdin);
    if (ferror(stdin) || n == sizeof text) {
        fprintf(stderr, "pack: can't read, or more than 16 MB\n");
        return 1;
    }
    run_model(&m, &c, text, n);
    for (int i = 0; i < 4; i++) {
        put_byte((unsigned char)(c.high >> 24));
        c.high <<= 8;
    }
    return fflush(stdout) != 0 || ferror(stdout) != 0; /* the second: a write before the last one failed */
}
