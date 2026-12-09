#!/usr/bin/env python3
"""Web of Shadows XEPACK unpacker / resource lister (Android port format).

Usage:
  xepack.py <pack.XEPACK> list [--names]
  xepack.py <pack.XEPACK> extract <outdir> [--names]

Requires the `nch` helper (scripts/pack/nch.c; build with `clang -O2 -o nch nch.c -llzo2`
after `pkg install liblzo`). nch is looked up as $NCH or next to this script.

The decompressed stream is the port's "amalga" stream: 0x20-byte pack header, then
resources, plus a directory of 44-byte records:
    u32 nameHash, typeId, dataOffset, dataSize, dataSize, 0, crc

See docs/RE_PACK_FORMAT.md.
"""
import os
import re
import struct
import subprocess
import sys

TYPE_NAMES = {
    1: "DESC", 2: "SIN", 3: "TXT", 4: "CSV", 5: "LANG", 6: "DSG", 7: "STC",
    8: "PCSTCR", 9: "PCSX(script)", 10: "PCGV", 11: "PCSV", 12: "GBMAP",
    14: "PCTEXTURE", 15: "PCFX", 16: "PCMATERIAL", 17: "PCMESH",
    18: "PCNGLSKELETON", 19: "PCSKEL", 20: "PCFONT", 21: "PCANIM",
    22: "PCSANIM", 23: "PCMORPH", 24: "PCEFXB", 25: "PCAPK(APKF)",
    26: "SKELMAP", 27: "PCCVX", 28: "VDEPOT", 29: "TILEMAP",
    30: "ENVIRONMENT", 31: "LIGHTBEHAVIOR", 81: "STALL", 82: "SLIM",
    83: "SLIMLIST", 84: "ALS", 85: "ASG", 86: "BAI", 87: "AB",
    88: "BOX_TRIG_INF", 89: "ENS", 90: "PCAC", 91: "FX_CACHE",
    92: "ENT", 93: "CUT", 94: "COLL", 95: "PCPACK",
}


def wos_hash(s):
    r = 0
    for c in s.lower().encode("latin1"):
        r = (r * 33 + c) & 0xFFFFFFFF
    return r


def type_name(t):
    return TYPE_NAMES.get(t, "?%d" % t)


def scan_records(d, start=0x40):
    recs = []
    for p in range(start, len(d) - 28, 4):
        h, t, off, sz, sz2, z, crc = struct.unpack_from(">7I", d, p)
        if not (1 <= t <= 0x70 and 0x800 <= off < len(d) and 0 < sz <= len(d)):
            continue
        if off + sz > len(d) or sz != sz2 or z != 0:
            continue
        recs.append(dict(at=p, hash=h, type=t, off=off, size=sz, crc=crc))
    return recs


def decompress(pack, nch, dump):
    os.makedirs(os.path.dirname(dump), exist_ok=True)
    subprocess.run([nch, pack, "-", dump], check=True)
    return open(dump, "rb").read()


def name_map(d, recs):
    """Recover names by hashing identifiers that appear as plaintext in the pack."""
    want = {r["hash"] for r in recs}
    found = {}
    for m in re.finditer(rb"[A-Za-z0-9_./\\-]{2,64}", d):
        h = wos_hash(m.group().decode("latin1"))
        if h in want:
            found.setdefault(h, m.group().decode("latin1"))
    return found


def cmd_list(d, recs, names):
    nm = name_map(d, recs) if names else {}
    print("records: %d   stream: %d bytes" % (len(recs), len(d)))
    for r in recs:
        print("@{at:06X} {h:08X} t={t:<3} {tn:<16} off={off:08X} size={size:08X} {n}".format(
            at=r["at"], h=r["hash"], t=r["type"], tn=type_name(r["type"]),
            off=r["off"], size=r["size"], n=nm.get(r["hash"], "")))


def cmd_extract(d, recs, outdir, names):
    nm = name_map(d, recs) if names else {}
    os.makedirs(outdir, exist_ok=True)
    for r in recs:
        n = nm.get(r["hash"])
        base = "%03d-%08X" % (r["type"], r["hash"]) + ("-" + n if n else "")
        path = os.path.join(outdir, base + ".bin")
        open(path, "wb").write(d[r["off"]:r["off"] + r["size"]])
        print("%-58s %10d" % (os.path.basename(path), r["size"]))


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    pack, cmd = argv[1], argv[2]
    nch = os.environ.get("NCH", os.path.join(os.path.dirname(os.path.abspath(__file__)), "nch"))
    dump = os.environ.get("WOS_DUMP") or os.path.join(
        os.environ.get("TMPDIR", "/tmp"), "wos", "dump.bin")
    d = decompress(pack, nch, dump)
    recs = scan_records(d)
    if cmd == "list":
        cmd_list(d, recs, "--names" in argv)
    elif cmd == "extract":
        outdir = argv[3] if len(argv) > 3 and not argv[3].startswith("--") else \
            os.path.splitext(os.path.basename(pack))[0]
        cmd_extract(d, recs, outdir, True)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main(sys.argv)
