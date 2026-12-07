#!/usr/bin/env python3
"""Wrap a flat Xbox 360 guest image in an ELF32 big-endian shim for `llvm-objdump`/`objdump`.

`scripts/decode_xex.py` produces a flat image whose first byte is the guest address `0x82000000`.
Disassemblers want a container, so this writes one big `.text` section placed at that address:

    python3 scripts/make_guest_elf.py "$PREFIX/tmp/wos_decoded.img" "$PREFIX/tmp/wos.elf"
    llvm-objdump -d --triple=powerpc-unknown-linux-gnu \
        --start-address=0x826A1470 --stop-address=0x826A15B0 "$PREFIX/tmp/wos.elf"

Guest code lives in `0x822C0000..0x82BDD000`; `0x82001000..0x8227F000` is `.rdata` (strings and
vtables) and is dumped with `llvm-objdump -s`. The shim is only a disassembly aid: it has no
program headers, so it cannot be executed.
"""

from __future__ import annotations

import struct
import sys

BASE = 0x82000000
ELF_HEADER_SIZE = 52
SECTION_HEADER_SIZE = 40
TEXT_OFFSET = 0x1000  # keep the image off offset zero so a stray null header is obvious


def build(image: bytes) -> bytes:
    shstr = b"\0.text\0.shstrtab\0"
    shstr_offset = TEXT_OFFSET + len(image)
    shstr_offset += (4 - shstr_offset % 4) % 4
    sh_offset = shstr_offset + len(shstr)
    sh_offset += (4 - sh_offset % 4) % 4
    size = sh_offset + 3 * SECTION_HEADER_SIZE
    out = bytearray(size)

    ident = b"\x7fELF" + bytes([1, 2, 1]) + bytes(9)  # 32-bit, big endian, current version
    out[0:ELF_HEADER_SIZE] = struct.pack(
        ">16sHHIIIIIHHHHHH", ident,
        2,      # e_type: ET_EXEC
        20,     # e_machine: EM_PPC
        1,      # e_version
        BASE,   # e_entry
        ELF_HEADER_SIZE,
        sh_offset,
        0,      # e_flags
        ELF_HEADER_SIZE,
        0, 0,   # no program headers
        SECTION_HEADER_SIZE,
        3,      # null, .text, .shstrtab
        2,      # e_shstrndx
    )
    out[TEXT_OFFSET:TEXT_OFFSET + len(image)] = image
    out[shstr_offset:shstr_offset + len(shstr)] = shstr

    def section(index: int, name: int, kind: int, flags: int, addr: int, offset: int,
                length: int) -> None:
        at = sh_offset + index * SECTION_HEADER_SIZE
        out[at:at + SECTION_HEADER_SIZE] = struct.pack(
            ">IIIIIIIIII", name, kind, flags, addr, offset, length, 0, 0, 4, 0)

    section(0, 0, 0, 0, 0, 0, 0)
    section(1, 1, 1, 0x6, BASE, TEXT_OFFSET, len(image))  # SHT_PROGBITS, ALLOC|EXEC
    section(2, 7, 3, 0, 0, shstr_offset, len(shstr))      # SHT_STRTAB
    return bytes(out)


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print("usage: make_guest_elf.py <image.img> <out.elf>", file=sys.stderr)
        return 2
    image = open(argv[1], "rb").read()
    if image[:2] != b"MZ":
        print(f"{argv[1]}: does not start with MZ; is it a decoded XEX image?", file=sys.stderr)
        return 1
    with open(argv[2], "wb") as out:
        out.write(build(image))
    print(f"wrote {argv[2]}: .text at {BASE:#010x}, {len(image)} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
