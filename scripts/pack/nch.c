/* nch.c — decompress a Spider-Man: Web of Shadows .XEPACK (NCH\0 / LZO1X blocks).
 *
 * Build:  pkg install liblzo
 *         clang -O2 -o nch nch.c -llzo2
 *
 * Usage:
 *   nch <pack.XEPACK>                    print block table + resource directory
 *   nch <pack.XEPACK> - <out.bin>        write the decompressed stream
 *
 * The decompressed stream is the port's "amalga" stream; resource records are
 * 44 bytes: u32 nameHash, typeId, dataOffset, dataSize, dataSize, 0, crc.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <lzo/lzo1x.h>

static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <pack> [-] [out.bin]\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("open"); return 1; }
    fseek(f, 0, SEEK_END); long fsz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *in = malloc(fsz);
    if (fread(in, 1, fsz, f) != (size_t)fsz) { perror("read"); return 1; }
    fclose(f);
    if (lzo_init() != LZO_E_OK) { fprintf(stderr, "lzo_init failed\n"); return 1; }

    size_t cap = 64u << 20, outn = 0;
    unsigned char *out = malloc(cap);
    size_t off = 0;
    int blk = 0;
    while (off + 32 <= (size_t)fsz) {
        const unsigned char *h = in + off;
        if (memcmp(h, "NCH\0", 4) != 0) break;
        uint32_t compSize = be32(h + 4), a2 = be32(h + 8), decompSize = be32(h + 12),
                 prev = be32(h + 16), a5 = be32(h + 20), blockEnd = be32(h + 24), a6 = be32(h + 28);
        if (!compSize || !decompSize || !blockEnd || blockEnd > fsz - off) {
            fprintf(stderr, "block %d: bad header (comp=%u decomp=%u end=%u)\n",
                    blk, compSize, decompSize, blockEnd);
            break;
        }
        size_t compStart = off + (blockEnd - compSize);
        if (compStart + compSize > off + blockEnd) { fprintf(stderr, "block %d: overlap\n", blk); break; }
        if (outn + decompSize > cap) { cap = (outn + decompSize) * 2; out = realloc(out, cap); }
        lzo_uint dl = decompSize;
        int r = lzo1x_decompress_safe(in + compStart, compSize, out + outn, &dl, NULL);
        if (r != LZO_E_OK) {
            fprintf(stderr, "block %d: lzo error %d (comp=%u decomp=%u)\n", blk, r, compSize, decompSize);
            break;
        }
        outn += dl;
        fprintf(stderr, "blk %d @0x%06zX comp=%u decomp=%u prev=%u end=%u a2=%08x a5=%08x a6=%u\n",
                blk, off, compSize, decompSize, prev, blockEnd, a2, a5, a6);
        blk++;
        off += blockEnd;
        while (off < (size_t)fsz && in[off] == 0xA1) off++;
    }
    fprintf(stderr, "blocks=%d decompressed=%zu bytes (file %ld)\n", blk, outn, fsz);
    if (outn < 64) { fprintf(stderr, "nothing decompressed\n"); return 1; }

    if (argc >= 3 && strcmp(argv[2], "-") == 0) {
        const char *dp = argc >= 4 ? argv[3] : "dump.bin";
        FILE *o = fopen(dp, "wb");
        if (!o) { perror(dp); return 1; }
        fwrite(out, 1, outn, o);
        fclose(o);
        fprintf(stderr, "dumped to %s\n", dp);
        return 0;
    }

    /* resource directory scan (see docs/RE_PACK_FORMAT.md §5) */
    printf("# records: hash type offset size\n");
    for (size_t p = 0x40; p + 28 <= outn; p += 4) {
        uint32_t h = be32(out + p), t = be32(out + p + 4), dOff = be32(out + p + 8),
                 dSz = be32(out + p + 12), dSz2 = be32(out + p + 16),
                 z = be32(out + p + 20), crc = be32(out + p + 24);
        if (t < 1 || t > 0x70 || dOff < 0x800 || !dSz || dOff + dSz > outn) continue;
        if (dSz != dSz2 || z != 0) continue;
        printf("0x%06zX %08X %-3u 0x%08X 0x%08X 0x%08X\n", p, h, t, dOff, dSz, crc);
    }
    return 0;
}
