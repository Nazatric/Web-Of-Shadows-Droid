#!/usr/bin/env python3
"""Decode a retail Xbox 360 XEX2 image into a flat guest-memory image.

The title's `game/default.xex` is an encrypted XEX2 (AES-CBC, no LZX compression): the executable
ships as an encrypted PE image, so `strings`, `objdump` and Ghidra cannot read it until it has been
decrypted. This script does the decryption through the host OpenSSL (`libcrypto.so.3`) because the
SDK's own decoder needs a title-linked build, which cannot be produced on the phone.

    python3 scripts/decode_xex.py game/default.xex "$PREFIX/tmp/wos_decoded.img"

The output is the guest image, addressed with `0x82000000` as its first byte (`image[va - base]`).
It is game data: keep it in `$PREFIX/tmp` and never commit it. `scripts/make_guest_elf.py` wraps it
in an ELF shim that `llvm-objdump` can disassemble.

Nothing here is title-specific: it parses the XEX header table (XEX2), the security info and the
file-format info, and handles "no compression" and "basic compression" blocks. LZX ("normal"
compression) is rejected with a clear message; this title does not use it.
"""

from __future__ import annotations

import ctypes
import ctypes.util
import struct
import sys

BASE = 0x82000000

# Retail console master key (the AES key that protects the per-image session key). Some builds also
# need one of the development keys; the decoder tries each known key and keeps the one whose output
# looks like a PE image.
MASTER_KEYS = [
    bytes([0x20, 0xB1, 0x85, 0xA5, 0x9D, 0x28, 0xFD, 0xC3,
           0x40, 0x58, 0x3F, 0xBB, 0x08, 0x96, 0xBF, 0x91]),
    bytes([0xA2, 0x6C, 0x10, 0xF7, 0x1F, 0xD9, 0x35, 0xE9,
           0x8B, 0x99, 0x92, 0x2C, 0xE9, 0x32, 0x15, 0x72]),
    bytes([0xA8, 0xB0, 0x05, 0x12, 0xED, 0xE3, 0x63, 0x8D,
           0xC6, 0x58, 0xB3, 0x10, 0x1F, 0x9F, 0x50, 0xD1]),
]

K_XEX2 = 0x58455832
K_FILE_FORMAT_INFO = 0x000003FF
K_COMPRESSION_NONE = 0
K_COMPRESSION_BASIC = 1
K_COMPRESSION_NORMAL = 2


class Crypto:
    """AES-128-CBC decryption with a zero IV, as the XEX format uses it."""

    def __init__(self) -> None:
        name = ctypes.util.find_library("crypto") or "libcrypto.so.3"
        self.lib = ctypes.CDLL(name)
        self.lib.AES_set_decrypt_key.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_void_p]
        self.lib.AES_set_decrypt_key.restype = ctypes.c_int
        self.lib.AES_cbc_encrypt.argtypes = [
            ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t,
            ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int,
        ]
        self.lib.AES_cbc_encrypt.restype = None

    def cbc(self, key: bytes, data: bytes) -> bytes:
        """Decrypt `data` with `key` and a zero IV (the CBC chain continues across calls only when
        the caller keeps one state; XEX chains per block group, see `blocks()` below)."""
        state = ctypes.create_string_buffer(244)
        if self.lib.AES_set_decrypt_key(key, 128, state) != 0:
            raise RuntimeError("AES_set_decrypt_key rejected a 128-bit key")
        size = len(data) & ~15
        out = ctypes.create_string_buffer(max(size, 1))
        iv = ctypes.create_string_buffer(16)
        self.lib.AES_cbc_encrypt(data[:size], out, size, state, iv, 0)
        return out.raw[:size]


def u32(data: bytes, offset: int) -> int:
    return struct.unpack_from(">I", data, offset)[0]


def u16(data: bytes, offset: int) -> int:
    return struct.unpack_from(">H", data, offset)[0]


def header_entries(data: bytes) -> dict[int, int]:
    count = u32(data, 0x14)
    entries: dict[int, int] = {}
    for index in range(count):
        at = 0x18 + index * 8
        if at + 8 > len(data):
            break
        key = u32(data, at)
        entries[key] = u32(data, at + 4)
    return entries


def security_info(data: bytes, security_offset: int) -> dict[str, int | bytes]:
    """XEX2SecurityInfoHeader, see rex/kernel/types/xex.h."""
    return {
        "header_size": u32(data, security_offset + 0x00),
        "image_size": u32(data, security_offset + 0x04),
        "load_address": u32(data, security_offset + 0x110),
        "aes_key": data[security_offset + 0x150:security_offset + 0x160],
    }


def blocks(data: bytes, format_offset: int) -> tuple[int, int, list[tuple[int, int]]]:
    info_size = u32(data, format_offset + 0x00)
    encryption = u16(data, format_offset + 0x04)
    compression = u16(data, format_offset + 0x06)
    table: list[tuple[int, int]] = []
    if compression == K_COMPRESSION_BASIC:
        count = (info_size - 8) // 8
        for index in range(count):
            at = format_offset + 8 + index * 8
            table.append((u32(data, at), u32(data, at + 4)))
    return encryption, compression, table


def decode(path: str) -> tuple[bytes, int]:
    data = open(path, "rb").read()
    if len(data) < 0x20 or u32(data, 0) != K_XEX2:
        raise SystemExit(f"{path}: not an unencrypted XEX2 header (magic 0x{u32(data, 0):08X})")

    header_size = u32(data, 0x08)
    security_offset = u32(data, 0x10)
    info = security_info(data, security_offset)
    entries = header_entries(data)
    if K_FILE_FORMAT_INFO not in entries:
        raise SystemExit("XEX has no file-format header; it may be a patch, not an image")

    encryption, compression, table = blocks(data, entries[K_FILE_FORMAT_INFO])
    image_size = int(info["image_size"])
    load_address = int(info["load_address"])
    print(f"header {header_size:#x} security {security_offset:#x} image {image_size:#x} "
          f"load {load_address:#08x} encryption {encryption} compression {compression}")
    if compression == K_COMPRESSION_NORMAL:
        raise SystemExit("this XEX uses LZX compression; use the SDK's decoder for it")
    if not table:
        table = [(image_size, 0)]

    crypto = Crypto()
    payload = data[header_size:]
    for index, master in enumerate(MASTER_KEYS):
        session = crypto.cbc(master, bytes(info["aes_key"]))
        image = bytearray(image_size)
        offset = 0
        out = 0
        for data_size, zero_size in table:
            if data_size:
                image[out:out + data_size] = crypto.cbc(session, payload[offset:offset + data_size])
                offset += data_size
            out += data_size + zero_size
        if bytes(image[:2]) == b"MZ":
            print(f"master key #{index}, session key {session.hex()}, "
                  f"consumed {offset:#x} of {len(payload):#x} payload bytes")
            return bytes(image), load_address
    raise SystemExit("no known master key decrypts this image")


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__.strip().splitlines()[0], file=sys.stderr)
        print("usage: decode_xex.py <default.xex> <out.img>", file=sys.stderr)
        return 2
    image, load_address = decode(argv[1])
    if load_address != BASE:
        print(f"note: image loads at {load_address:#08x}, not {BASE:#08x}")
    with open(argv[2], "wb") as out:
        out.write(image)
    pe = image.find(b"PE\0\0")
    print(f"wrote {argv[2]}: {len(image)} bytes, PE header at {pe:#x}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
