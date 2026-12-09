#!/usr/bin/env python3
"""Parse a Web of Shadows `.LANG` blob (resource type 5) into TSV.

Usage:
  lang.py <LANG blob.bin> [out.tsv]

Carve the blob first with xepack.py:
  python3 xepack.py game/packs/GLOBALTEXT_ENGLISH.XEPACK extract /tmp/gt --names
  python3 lang.py /tmp/gt/005-*.bin > docs/re_lang_english.tsv

Format (big-endian, Android port):
  header     12 34 56 78, 0x10, <size>, ... , <string count> ...
  strings    at +0x4F18, records: u32 len, 0x15BADBAD, 0x15BADBAD, text[len],
             0x00, then 0xA1 padding to a 4-byte boundary
  index      u32 count, then count x u32 length[i]   (mirrors the record lengths)

The script validates the length table, so a successful run proves the parse.

See docs/RE_LANG_STRINGS.md.
"""
import struct
import sys

STRING_MARKER = 0x15BADBAD
# Verified against GLOBALTEXT_ENGLISH.XEPACK (5050 strings).
DEFAULT_STRING_START = 0x4F18


def parse_lang(data, start=DEFAULT_STRING_START):
    strings = []          # (offset, length, text)
    pos = start
    while pos + 12 <= len(data):
        length, m1, m2 = struct.unpack_from(">3I", data, pos)
        if m1 != STRING_MARKER or m2 != STRING_MARKER:
            break
        if length == 0 or length > 0x2000:
            break
        text = data[pos + 12:pos + 12 + length].decode("latin1")
        strings.append((pos, length, text))
        nxt = (pos + 12 + length + 1 + 3) & ~3
        while nxt < len(data) and data[nxt] == 0xA1:
            nxt += 1
        pos = nxt

    index_count = None
    lengths = []
    if pos + 4 <= len(data):
        index_count = struct.unpack_from(">I", data, pos)[0]
        if index_count == len(strings):
            lengths = list(struct.unpack_from(
                ">%dI" % index_count, data, pos + 4))
    return strings, index_count, lengths, pos


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    data = open(argv[1], "rb").read()
    magic = struct.unpack_from(">I", data, 0)[0]
    if magic != 0x12345678:
        sys.exit("not a 12 34 56 78 resource (magic %08X)" % magic)

    strings, index_count, lengths, end = parse_lang(data)
    table_ok = index_count == len(strings) and \
        all(l == t[1] for l, t in zip(lengths, strings))

    out = open(argv[2], "w") if len(argv) > 2 else sys.stdout
    out.write("# index\tlang_offset\tlength\ttext\n")
    for i, (off, length, text) in enumerate(strings):
        # Escape tabs/newlines so the TSV stays one row per string.
        safe = text.replace("\\", "\\\\").replace("\t", "\\t").replace("\n", "\\n")
        out.write("%d\t0x%06X\t%d\t%s\n" % (i, off, length, safe))
    if out is not sys.stdout:
        out.close()

    sys.stderr.write("strings=%d  end=0x%X  index_count=%s  length_table=%s\n" % (
        len(strings), end, index_count, "OK" if table_ok else "MISMATCH"))
    if not table_ok:
        sys.exit("length table did not validate")


if __name__ == "__main__":
    main(sys.argv)
