/* fuzz_sidecar.c: libFuzzer target 8 — a .gpri sidecar (GPSSIDE1) and its files, opened and asked by the browser reader as if they
 * lay on a web server (steps 45, tests/wasm/remote_host.h). Built from the browser reader's sources (WASM_SRC), not the program's.
 * catches: reading past a sidecar's root or pages, a table size or estimate that overflows, a question that never ends because
 * nothing is asked for, and another answer than the files themselves give, whenever the sidecar really belongs to them.
 *
 * Input: 32 bytes of control, the sidecar, and up to three files. Control: 4 x u32 their sizes, u64 the seed of the questions and
 * of what is delivered when, and a byte whose bit 0 means: without the sidecar, bit 1: without its pages. The manifest is the one in the sidecar. Files that begin
 * like a table of zones (step 48) are the tables of the sidecar's first set: one for each file with points, in this order. */
#define _POSIX_C_SOURCE 200809L

#include "fuzz_targets.h"

#include <zlib.h>

#include "../wasm/remote_host.h"
#include "gpt2.h"
#include "remote.h"
#include "wm.h"

#define CONTROL 32u
#define PARTS 3u
#define QUESTIONS 3

int gpsw_verify_handle(int handle, uint64_t size);

static uint64_t honest_answers;

uint64_t fuzz_sidecar_answers(void)
{
    return honest_answers;
}

/* One array of a table in the file (`size` bytes for each of its entries, and `extra` at its end), compared with what the page has
 * of it from entry `first` on. */
static int same_part(const struct host_file *f, uint64_t at, uint64_t size, uint64_t extra, uint64_t first, uint64_t used, const unsigned char *page)
{
    return memcmp(f->data + at + first * size, page, (size_t)(used * size + extra)) == 0;
}

/* Every page either has a wrong checksum, and will be refused, or says the same as the file, which is valid in itself. */
static int belongs(const struct host_file *side, int there, int here)
{
    const struct host_file *f = &files[here];
    const struct remote_index *ix = remote_index_of(there);
    if (gpsw_verify_handle(here, f->size) != 0 || f->size < GPT2_HEADER_SIZE || memcmp(f->data, ix->head, GPT2_HEADER_SIZE) != 0)
        return 0;
    const uint64_t blocks = get64(f->data + 280), tiles = get64(f->data + 288), dir = get64(f->data + 312), index = get64(f->data + 320);
    const uint64_t times = get64(f->data + 344), levels = get32(f->data + 376), lines = get64(f->data + 24) / 448u + 1u;
    const uint64_t chunks = (lines + 63u) / 64u, crcs = times + WM_HEADER_SIZE + levels * lines * 64u;
    if (ix->time_head != NULL && memcmp(f->data + times, ix->time_head, WM_HEADER_SIZE) != 0)
        return 0;
    const struct remote_table *const table[3] = {&ix->dir, &ix->tiles, &ix->time};
    for (uint32_t k = 0u; k < 3u; k++) {
        const struct remote_table *t = table[k];
        const uint64_t entries = k == 0u ? blocks : k == 1u ? tiles : chunks, of_level = k == 2u && levels != 0u ? t->pages / levels : t->pages;
        uint64_t ones = 0u;
        for (uint32_t page = 0u; page < t->pages; page++) {
            const uint64_t in_level = page % of_level, first = in_level * t->per_page;
            const uint64_t used = entries - first < t->per_page ? entries - first : t->per_page, n = t->per_page;
            const unsigned char *p = side->data + t->off + (uint64_t)page * t->page_bytes;
            uint64_t start = 0u;
            int same;
            if (k == 0u) {
                start = get64(f->data + dir + 8u * first);
                same = same_part(f, dir, 8u, 0u, first, used, p) && same_part(f, dir + 8u * blocks, 8u, 8u, first, used, p + 8u * n) &&
                       same_part(f, dir + 16u * blocks + 8u, 4u, 0u, first, used, p + 16u * n + 8u);
            } else if (k == 1u) {
                start = get64(f->data + index + 32u * first);
                same = same_part(f, index, 32u, 0u, first, used, p);
            } else {
                const uint64_t level = page / of_level * chunks;
                same = same_part(f, crcs, 4u, 0u, level + first, used, p) &&
                       same_part(f, crcs + 4u * levels * chunks, 2u, 0u, level + first, used, p + 4u * n);
                start = ones = in_level == 0u ? 0u : ones;
                for (uint64_t c = 0u; c < used; c++) {
                    const unsigned char *one = f->data + crcs + 4u * levels * chunks + 2u * (level + first + c);
                    ones += (uint64_t)one[0] | (uint64_t)one[1] << 8;
                }
            }
            const unsigned char *root = t->root + 12u * (size_t)page;
            if (get64(root + 4) != start || (!same && get32(root) == crc32(0u, p, t->page_bytes)))
                return 0;
        }
    }
    return 1;
}

/* How many points lie in each bin of time is in the sidecar, too, and a reader can't see that it's wrong there (docs/FORMAT.md §7.6): the files here say what is right.
 * If they give no histogram, the questions must show that there is none on the server either. */
static int right_histograms(struct gpsw_ds *here, const unsigned char *hist)
{
    int right = 1;
    for (uint32_t bins = 64u; right && bins <= 256u; bins *= 2u) {
        char target[120];
        snprintf(target, sizeof target, "/api/datasets/x/histogram?bbox=-180,-85.05112877980659,180,85.05112877980659&bins=%" PRIu32, bins);
        if (gpsw_ask(here, "GET", target, "", "https", "maps.example") != 200)
            return 1;
        char *const text = answer_text();
        const char *at = strstr(text, "\"counts\":[");
        for (uint32_t i = 0u; right && i < bins; i++, hist += 8) {
            char *end = NULL;
            at = at != NULL ? strpbrk(at, i == 0u ? "[" : ",") : NULL;
            if (at == NULL)
                die("a histogram without %" PRIu32 " bins", bins);
            right = strtoull(++at, &end, 10) == get64(hist);
        }
        free(text);
    }
    return right;
}

static void close_all(struct data *d, unsigned char *const *copies)
{
    if (d->there != NULL)
        gpsw_close(d->there);
    if (d->here != NULL)
        gpsw_close(d->here);
    for (int i = 0; i < file_count; i++) {
        free(files[i].got);
        free(files[i].have);
    }
    for (uint32_t i = 0u; i < 1u + PARTS; i++)
        free(copies[i]);
    file_count = 0;
}

/* The tables among the files, if there is one for each file with points. Nobody tells the reader how large a table on a server is, so it goes by what the table
 * says. The one that is here has that size, with zeros for what is missing: then it must get the same answers, also if the other one was cut short. */
static void take_tables(struct data *d, const uint32_t *tables, uint32_t n, unsigned char *const *copies, const uint64_t *sizes, const unsigned char *side)
{
    struct zones *z = &d->zones[0];
    const uint64_t zset = side != NULL && get32(side + 56) == 5u ? get64(side + 64 + 72 + 8) : 0u;
    if (n == 0u || n != gpsw_zone_files(d->there))
        return;
    snprintf(z->name, sizeof z->name, "%.32s", zset != 0u ? (const char *)side + zset : "z"); /* the reader has checked where it lies */
    for (uint32_t i = 0u; i < n; i++) {
        const uint64_t says = get64(copies[tables[i]] + 48), size = sizes[tables[i]];
        z->here[i] = add_bytes(copies[tables[i]], size, 0);
        z->there[i] = add_bytes(copies[tables[i]], size, 1);
        z->sizes[i] = files[z->here[i]].size = says != 0u ? says : size;
        files[z->here[i]].filled = says != 0u && says < size ? says : size;
    }
    d->sets = 1;
}

int fuzz_sidecar_one(const uint8_t *data, size_t size)
{
    if (size < CONTROL)
        return 0;
    static struct data d; /* its table of places is large */
    memset(&d, 0, sizeof d);
    unsigned char *copies[1u + PARTS] = {NULL}; /* each exactly as large as it is, so that ASan sees a read past its end */
    uint64_t side_size = 0u, sizes[PARTS], all_sizes[1u + PARTS];
    uint32_t tables[PARTS], table_count = 0u;
    size_t left = size - CONTROL;
    const uint8_t *at = data + CONTROL;
    int local[PARTS];
    const int plain = (data[24] & 1u) != 0u;
    for (uint32_t i = 0u; i < 1u + PARTS; i++) {
        const size_t n = get32(data + 4u * i) < left ? get32(data + 4u * i) : left;
        if (n < GPT2_HEADER_SIZE) /* none, or none that could be one */
            continue;
        copies[i] = malloc(n);
        if (copies[i] == NULL)
            die("out of memory");
        memcpy(copies[i], at, n);
        at += n;
        left -= n;
        all_sizes[i] = n;
        if (i == 0u) {
            d.side = add_bytes(copies[i], n, 1);
            side_size = n;
        } else if (memcmp(copies[i], "GPSSIDE1\1\0\0\0GPZT", 16u) == 0) {
            tables[table_count++] = i;
        } else {
            local[d.parts] = add_bytes(copies[i], n, 0);
            sizes[d.parts] = n;
            d.handles[d.parts++] = add_bytes(copies[i], n, 1);
        }
    }
    rng_state = get64(data + 16);
    lasting = 1;
    lying = 1;
    wrong_total = 0u;
    const unsigned char *side = copies[0];
    if (d.parts == 0u || (side == NULL && !plain)) {
        close_all(&d, copies);
        return 0;
    }
    const uint64_t man_off = side == NULL ? 0u : get64(side + 64 + 8);
    uint64_t man_len = side == NULL ? 0u : get64(side + 64 + 16);
    if (man_off > side_size || man_len > side_size - man_off || man_len < GPT2_HEADER_SIZE)
        man_len = 0u;
    unsigned char *const man = man_len != 0u ? malloc((size_t)man_len) : NULL; /* like the files: exactly as large as it is */
    if (man != NULL)
        memcpy(man, side + man_off, (size_t)man_len);
    d.head = man != NULL ? man : files[local[0]].data;
    d.head_len = man != NULL ? (uint32_t)man_len : GPT2_HEADER_SIZE;
    d.size = man != NULL ? man_len : files[local[0]].size;
    d.no_pages = !plain && (data[24] & 2u) != 0u;
    if (plain) {
        d.side = -1;
        d.parts = man != NULL ? d.parts : 1u;
    }
    /* The page knows the sidecar's size from the server, and compares. */
    if (open_there(&d) != NULL || (!plain && get64(side + 48) != files[d.side].size)) {
        close_all(&d, copies);
        free(man);
        return 0;
    }
    int honest = 1;
    for (uint32_t i = 0u; honest && !plain && !d.no_pages && i < d.parts; i++)
        honest = belongs(&files[d.side], d.handles[i], local[i]);
    if (honest) {
        d.here = man != NULL ? gpsw_open_manifest(man, (uint32_t)man_len, local, sizes, d.parts, "x") : gpsw_open(local[0], sizes[0], "x", 0);
        honest = d.here != NULL;
        for (uint32_t i = 0u; honest && (plain || d.no_pages) && i < d.parts; i++)
            honest = gpsw_verify_handle(local[i], sizes[i]) == 0;
        /* else a file isn't valid itself: what it answers depends on which of its parts are looked at first */
        if (honest && !plain && get64(side + 64 + 2 * 24 + 16) != 0u)
            honest = right_histograms(d.here, side + get64(side + 64 + 2 * 24 + 8));
    }
    lying = !honest;
    take_tables(&d, tables, table_count, copies, all_sizes, plain ? NULL : side);
    if (gpsw_ask(d.there, "GET", "/api/datasets/x/zonal", "", "https", "maps.example") != 200)
        die("%s", gpsw_last_error());
    if (honest)
        (void)open_zones(&d, d.here); /* or they aren't there for either */
    describe(&d, d.there);
    if (honest) {
        char box[200];
        snprintf(box, sizeof box, "%.9f,%.9f,%.9f,%.9f", d.box[0], d.box[1], d.box[2], d.box[3]);
        add_places(&d, box, 64, 64u);
        find_names(&d);
    }
    for (int i = 0; i < QUESTIONS; i++) {
        static struct question q;
        struct answer want = {.bytes = NULL}, got = {.bytes = NULL};
        uint64_t rounds;
        if (i == 0) /* the whole world: so it shows if anything stays of the input before */
            q = (struct question){.kind = TILE, .method = "GET", .target = "/tiles/x/0/0/0.counts"};
        else
            do
                next_question(&d, &q);
            while ((q.kind == TILE && below(4u) != 0u) || (d.sets > 0 && i == 1 && q.kind != ZONAL)); /* tiles take the longest: 65,536 pixels */
        if (honest)
            take_answer(&want, &q, ask(&d, d.here, &q));
        const enum outcome how = ask_there(&d, &q, &got, &rounds);
        if (honest && how == ANSWERED) {
            must_be_the_same("the files", &q, &want, &got);
            honest_answers++;
        }
        free(want.bytes);
        free(got.bytes);
        if (below(2u) == 0u)
            forget();
    }
    close_all(&d, copies);
    free(man);
    return 0;
}

#ifdef GPSTILES_LIBFUZZER
extern size_t LLVMFuzzerMutate(uint8_t *Data, size_t Size, size_t MaxSize);

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void add64(uint8_t *p, int64_t v)
{
    const uint64_t sum = get64(p) + (uint64_t)v;
    put32(p, (uint32_t)sum);
    put32(p + 4, (uint32_t)(sum >> 32));
}

/* How many sections the sidecar has, the last of them PAGE. */
static uint32_t sections_of(const uint8_t *side)
{
    return get32(side + 56) == 5u ? 5u : 4u;
}

/* The record of table k (0 to 2) of file i in the root, or NULL if the sidecar isn't one. */
static uint8_t *table_of(uint8_t *side, size_t size, uint32_t i, uint32_t k)
{
    const uint64_t root = get64(side + 64 + 24 + 8), bytes = get64(side + 64 + 24 + 16);
    if (root > size || bytes > size - root || bytes < 8u || i >= get32(side + root) || i >= PARTS || 8u + (i + 1u) * 64u > bytes)
        return NULL;
    return side + root + 8u + i * 64u + 16u + 16u * k;
}

/* Takes `n` bytes out of section `s` at `at`, or puts `n` zeros there if grow. All that lies behind moves with its offsets, and only
 * the checksums are wrong then. The new size of the whole input, or the old one if that can't be done. */
static size_t resize(uint8_t *in, size_t size, size_t cap, uint32_t s, uint64_t at, size_t n, int grow)
{
    uint8_t *side = in + CONTROL, *const section = side + 64u + 24u * s;
    const size_t side_size = get32(in);
    if (side_size < 512u || side_size > size - CONTROL || at < get64(section + 8) || at - get64(section + 8) > get64(section + 16) ||
        at > side_size || (grow ? n > cap - size : n > side_size - at || n > get64(section + 8) + get64(section + 16) - at))
        return size;
    const int64_t by = grow ? (int64_t)n : -(int64_t)n;
    for (uint32_t i = 0u; i < PARTS; i++) {
        for (uint32_t k = 0u; k < 3u; k++) {
            uint8_t *t = table_of(side, side_size, i, k);
            if (t != NULL && get32(t + 4) != 0u && get64(t + 8) > at)
                add64(t + 8, by);
        }
    }
    add64(section + 16, by);
    for (uint32_t i = s + 1u; i < sections_of(side); i++)
        add64(side + 64u + 24u * i + 8u, by);
    add64(side + 48, by);
    put32(in, get32(in) + (uint32_t)by);
    if (grow) {
        memmove(side + at + n, side + at, size - CONTROL - at);
        memset(side + at, 0, n);
        return size + n;
    }
    memmove(side + at, side + at + n, size - CONTROL - at - n);
    return size - n;
}

/* The last page of a table goes, or comes twice, together with what the root says of it. */
static size_t another_page(uint8_t *in, size_t size, size_t cap, uint32_t i, uint32_t k, int grow)
{
    uint8_t *const side = in + CONTROL, *t = get32(in) <= size - CONTROL ? table_of(side, get32(in), i, k) : NULL;
    if (t == NULL || get32(t + 4) == 0u || get32(t + 4) > 4096u || get32(t) > 4096u)
        return size;
    const uint64_t root = get64(side + 64 + 24 + 8);
    uint64_t rec = root + 8u + (uint64_t)get32(side + root) * 64u;
    for (uint32_t f = 0u; f < get32(side + root); f++) {
        if (f >= PARTS || rec + 512u > get32(in))
            return size;
        rec += 512u + ((side[rec + 20u] & 1u) != 0u ? 192u : 0u);
    }
    for (uint32_t f = 0u; f < i || (f == i && k > 0u); f++)
        for (uint32_t j = 0u; j < (f == i ? k : 3u); j++)
            rec += 12u * (uint64_t)get32(table_of(side, get32(in), f, j) + 4);
    rec += 12u * (uint64_t)(get32(t + 4) - 1u);
    const uint32_t bytes = get32(t) * (k == 0u ? 20u : k == 1u ? 32u : 6u) + (k == 0u ? 8u : 0u);
    const uint64_t last = get64(t + 8) + (uint64_t)(get32(t + 4) - 1u) * bytes;
    if (last > get32(in) || bytes > get32(in) - last || rec + 12u > get32(in))
        return size;
    uint8_t *kept = grow ? malloc(bytes + 12u) : NULL;
    if (grow && kept == NULL)
        return size;
    if (grow) {
        memcpy(kept, side + last, bytes);
        memcpy(kept + bytes, side + rec, 12u);
    }
    put32(t + 4, get32(t + 4) + (grow ? 1u : UINT32_MAX));
    size_t now = resize(in, size, cap, sections_of(side) - 1u, grow ? last + bytes : last, bytes, grow); /* PAGE first: ROOT lies before it */
    if (grow && now != size)
        memcpy(side + last + bytes, kept, bytes);
    const size_t then = resize(in, now, cap, 1u, grow ? rec + 12u : rec, 12u, grow);
    if (grow && then != now)
        memcpy(side + rec + 12u, kept + bytes, 12u);
    free(kept);
    return then;
}

/* All checksums of the sidecar from the pages up, as far as its own numbers lead to them. */
static void repair(uint8_t *side, size_t size, int pages_too)
{
    if (size < 512u)
        return;
    const uint64_t root = get64(side + 64 + 24 + 8), root_bytes = get64(side + 64 + 24 + 16);
    if (pages_too && root <= size && root_bytes <= size - root && root_bytes >= 8u) {
        const uint32_t n = get32(side + root);
        uint64_t rec = root + 8u + (uint64_t)n * 64u;
        for (uint32_t i = 0u; i < n && n <= PARTS && rec + 512u <= root + root_bytes; i++)
            rec += 512u + ((side[rec + 20u] & 1u) != 0u ? 192u : 0u);
        for (uint32_t k = 0u; n <= PARTS && k < 3u * n && root + 8u + (uint64_t)n * 64u <= root + root_bytes; k++) {
            const uint8_t *t = side + root + 8u + k / 3u * 64u + 16u + 16u * (k % 3u);
            const uint64_t bytes = (uint64_t)get32(t) * (k % 3u == 0u ? 20u : k % 3u == 1u ? 32u : 6u) + (k % 3u == 0u ? 8u : 0u), off = get64(t + 8);
            for (uint32_t p = 0u; p < get32(t + 4) && rec + 12u <= root + root_bytes; p++, rec += 12u)
                if (off <= size && bytes <= size && p * bytes + bytes <= size - off)
                    put32(side + rec, (uint32_t)crc32(0u, side + off + p * bytes, (uInt)bytes));
        }
    }
    for (uint32_t i = 0u; i < sections_of(side); i++) {
        const uint64_t off = get64(side + 64u + 24u * i + 8u), bytes = get64(side + 64u + 24u * i + 16u);
        if (off <= size && bytes <= size - off)
            put32(side + 64u + 24u * i + 4u, (uint32_t)crc32(0u, side + off, (uInt)bytes));
    }
    put32(side + 508, (uint32_t)crc32(0u, side, 508u));
}

size_t LLVMFuzzerCustomMutator(uint8_t *Data, size_t Size, size_t MaxSize, unsigned int Seed)
{
    if (Size < CONTROL + 512u)
        return LLVMFuzzerMutate(Data, Size, MaxSize);
    if ((Seed & 7u) == 0u) { /* the same files, other questions */
        (void)LLVMFuzzerMutate(Data + 16, 9u, 9u);
        return Size;
    }
    if ((Seed & 7u) == 2u && get32(Data) >= 512u && get32(Data) <= Size - CONTROL) { /* sections and tables of another size */
        uint64_t r = Seed;
        uint32_t what;
        size_t now = Size;
        do {
            r = r * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
            what = (uint32_t)(r >> 32);
            const uint32_t s = (what >> 20) % sections_of(Data + CONTROL), grow = what >> 6 & 1u;
            const uint8_t *section = Data + CONTROL + 64u + 24u * s;
            const uint64_t bytes = get64(section + 16) <= get32(Data) ? get64(section + 16) : 0u;
            const uint64_t n = (what & 1u) != 0u ? bytes : 1u + (what >> 12) % ((what & 2u) != 0u ? 16u : bytes + 1u); /* all, little, or some */
            now = (what & 4u) != 0u ? another_page(Data, now, MaxSize, s % PARTS, (what >> 7) % 3u, (int)grow)
                                    : resize(Data, now, MaxSize, s, get64(section + 8) + bytes - (grow != 0u || n > bytes ? 0u : n), (size_t)n, (int)grow);
        } while ((what & 0x600u) != 0u);
        repair(Data + CONTROL, get32(Data) < now - CONTROL ? get32(Data) : now - CONTROL, 1);
        return now;
    }
    const size_t n = (Seed & 7u) == 1u ? LLVMFuzzerMutate(Data, Size, MaxSize)
                                       : CONTROL + LLVMFuzzerMutate(Data + CONTROL, Size - CONTROL, Size - CONTROL);
    if (n < CONTROL)
        return n;
    if (n < Size && (Seed & 7u) != 1u)
        memset(Data + n, 0, Size - n); /* the files stay where they are */
    const size_t end = (Seed & 7u) == 1u ? n : Size, side = get32(Data) < end - CONTROL ? get32(Data) : end - CONTROL;
    if ((Seed & 8u) != 0u)
        repair(Data + CONTROL, side, (Seed & 16u) != 0u);
    return end;
}

int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size)
{
    return fuzz_sidecar_one(Data, Size);
}
#endif
