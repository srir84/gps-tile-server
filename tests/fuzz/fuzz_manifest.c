/* fuzz_manifest.c: libFuzzer target 7 — strict GPSMAN1 .gpsm manifest wire parser on exact-sized ASan
 * buffers + canonical round-trip re-encode parity + CRC-repairing custom mutator (steps 38, 41).
 * catches: .gpsm buffer over-reads, integer overflows in slot/grid/total arithmetic, overlapping or
 * unsorted segment acceptance, unsafe segment filename acceptance, or encode/decode wire drift. */
#include "fuzz_targets.h"

#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "manifest.h"

static uint64_t g_manifest_ok_hits = 0u;

uint64_t fuzz_manifest_ok_hits(void)
{
    return g_manifest_ok_hits;
}

static void fuzz_abort(void)
{
    abort();
}

int fuzz_manifest_one(const uint8_t *data, size_t size)
{
    unsigned char *exact = malloc(size > 0u ? size : 1u);
    if (exact == NULL)
        return 0;
    if (size > 0u)
        memcpy(exact, data, size);

    struct manifest_wire w;
    char err[128];
    int rc = manifest_parse_buf(exact, size, &w, err, sizeof err);
    if (rc == 0) {
        g_manifest_ok_hits++;
        unsigned char re[MANIFEST_MAX_FILE_SIZE];
        size_t re_len = 0u;
        struct mapstats_notes notes;
        manifest_encode_wire(&w, manifest_load_notes(&w, exact, size, &notes), re, &re_len);
        if (re_len != size || memcmp(re, exact, size) != 0)
            fuzz_abort();
    }

    free(exact);
    return 0;
}

#ifdef GPSTILES_LIBFUZZER
extern size_t LLVMFuzzerMutate(uint8_t *Data, size_t Size, size_t MaxSize);

static void put_le32_m(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Writes the statistics that the notes lead to into the header, if they lead to any: else changed notes are never taken. */
static void follow_notes(uint8_t *header, const uint8_t *notes_bytes)
{
    struct manifest_wire w;
    struct mapstats_notes notes;
    struct build_header h;
    memset(&h, 0, sizeof h);
    for (unsigned k = 0u; k < 8u; k++)
        h.count |= (uint64_t)header[56u + k] << (8u * k);
    w.has_notes = 1;
    if (mapstats_from_notes(manifest_load_notes(&w, notes_bytes, MAPSTATS_NOTES_SIZE, &notes), &h) != 0)
        return;
    const uint32_t view[4] = {h.view_min_x, h.view_min_y, h.view_max_x, h.view_max_y};
    for (unsigned k = 0u; k < 4u; k++)
        put_le32_m(header + 80u + 4u * k, view[k]);
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        put_le32_m(header + 96u + 8u * z, (uint32_t)h.max_pixel_count[z]);
        put_le32_m(header + 100u + 8u * z, (uint32_t)(h.max_pixel_count[z] >> 32));
    }
}

size_t LLVMFuzzerCustomMutator(uint8_t *Data, size_t Size, size_t MaxSize, unsigned int Seed)
{
    size_t n = LLVMFuzzerMutate(Data, Size, MaxSize);
    /* Repair the checksums of the header, entries and notes on 75% of mutations so libFuzzer penetrates deep validation. */
    if ((Seed & 3u) != 0u && n >= MANIFEST_HEADER_SIZE && memcmp(Data, MANIFEST_MAGIC, 8u) == 0) {
        size_t ent_len = n - MANIFEST_HEADER_SIZE;
        if ((Data[20] & MANIFEST_FLAG_NOTES) != 0u && ent_len >= MAPSTATS_NOTES_SIZE) {
            ent_len -= MAPSTATS_NOTES_SIZE;
            put_le32_m(Data + 320u, (uint32_t)crc32(0u, Data + n - MAPSTATS_NOTES_SIZE, MAPSTATS_NOTES_SIZE));
            if ((Seed & 4u) != 0u)
                follow_notes(Data, Data + n - MAPSTATS_NOTES_SIZE);
        }
        if ((ent_len % MANIFEST_ENTRY_SIZE) == 0u && ent_len > 0u) {
            uint32_t ecrc = (uint32_t)crc32(0u, Data + MANIFEST_HEADER_SIZE, (uInt)ent_len);
            put_le32_m(Data + 40u, ecrc);
        }
        uint8_t tmp[MANIFEST_HEADER_SIZE];
        memcpy(tmp, Data, sizeof tmp);
        memset(tmp + 16u, 0, 4u);
        uint32_t hcrc = (uint32_t)crc32(0u, tmp, sizeof tmp);
        put_le32_m(Data + 16u, hcrc);
    }
    return n;
}

int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size)
{
    return fuzz_manifest_one(Data, Size);
}
#endif
