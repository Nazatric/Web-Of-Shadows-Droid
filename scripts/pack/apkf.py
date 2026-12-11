#!/usr/bin/env python3
"""List / extract a Web of Shadows `APKF` asset archive (resource type 25).

The APKF blob usually lives inside a .XEPACK; use xepack.py to carve it first, or
point this tool at the whole pack with an offset:

  apkf.py <file> [offset] [size]            list files
  apkf.py <file> [offset] [size] --extract <dir>

Format (big-endian, this port):
  header       4s6I: "APKF", version, flagField, boolField,
                    componentTypeCount, componentTablePtr, fileTablePtr
  components   24 B each: 4s5I = fourCC, extHandler, f2, f3, dataSize, dataOffset
  file tables  20 B each: 4s?/5I = fourCC, unk0, nActiveComponents,
                    pFileHeaderTable, nFileHeaders; then one u32 alignment per component
  files        u32 pFilename, u32 filenameHash, then componentSizes[nActiveComponents];
               filename is a C string at fileHeader + pFilename
  component data is read sequentially from each component cursor with
      pos = ((pos - 1) + align) & ~(align - 1)

See docs/RE_PACK_FORMAT.md §7.
"""
import os
import struct
import sys


class Cursor:
    def __init__(self, address, pos=0):
        self.address = address
        self.pos = pos

    def read(self, data, n, align):
        rp = (self.pos - 1) + align & ~(align - 1)
        start = self.address + rp
        self.pos = rp + n
        return data[start:start + n], (start, start + n)


class APKF:
    def __init__(self, data):
        self.data = data
        magic, ver, flagf, boolf, ctype, ctbl, ftbl = struct.unpack_from(">4s6I", data, 0)
        if magic != b"APKF":
            raise ValueError("not an APKF (magic %r)" % magic)
        self.ver, self.flagf, self.boolf = ver, flagf, boolf
        self.ctbl = ctbl + 20
        self.comps = []
        off = self.ctbl
        for _ in range(ctype):
            t, ext, f2, f3, dsz, doff = struct.unpack_from(">4s5I", data, off)
            base = off + 20 + doff
            self.comps.append(dict(type=t, ext=ext, f2=f2, f3=f3, dsz=dsz,
                                   base=base, cur=Cursor(base)))
            off += 24
        self.headers = []
        off = 28
        while off + 20 <= len(data) and struct.unpack_from(">I", data, off)[0] != 0:
            t, unk0, nact, pfht, nfh = struct.unpack_from(">5I", data, off)
            pfht = off + 12 + pfht
            align = struct.unpack_from(">" + "I" * len(self.comps), data, off + 20)
            self.headers.append(dict(type=t, unk0=unk0, nact=nact, pfht=pfht,
                                     nfh=nfh, align=align, off=off))
            off += 20 + 4 * len(self.comps)
        self.files = []
        for h in self.headers:
            off = h["pfht"]
            for _ in range(h["nfh"]):
                start = off
                pname, fhash = struct.unpack_from(">II", data, off)
                off += 8
                sizes = list(struct.unpack_from(">" + "I" * h["nact"], data, off))
                off += 4 * h["nact"]
                end = data.find(b"\x00", start + pname)
                name = data[start + pname:end].decode("latin1")
                segs = []
                for k, sz in enumerate(sizes):
                    _, seg = self.comps[k]["cur"].read(data, sz, h["align"][k] & 0xFFFFFF)
                    segs.append(seg)
                self.files.append(dict(hdr=h, name=name, hash=fhash, sizes=sizes,
                                       segs=segs, off=start))

    @property
    def fourcc(self):
        return [h["type"].to_bytes(4, "big")[::-1].decode("latin1", "replace")
                for h in self.headers]


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    path = argv[1]

    def _num(value):
        try:
            return int(value, 0)
        except (TypeError, ValueError):
            return None

    off = _num(argv[2]) if len(argv) > 2 else None
    sz = _num(argv[3]) if len(argv) > 3 else None
    off = 0 if off is None else off
    data = open(path, "rb").read()
    data = data[off:off + sz] if sz else data[off:]
    a = APKF(data)
    if "--extract" in argv:
        outdir = argv[argv.index("--extract") + 1]
        os.makedirs(outdir, exist_ok=True)
        for f in a.files:
            for i, (s, e) in enumerate(f["segs"]):
                base = "%s.%s" % (f["name"] or ("0x%08X" % f["hash"]),
                                  f["hdr"]["type"].to_bytes(4, "big")[::-1].decode("latin1", "replace"))
                if len(f["segs"]) > 1:
                    base += ".c%d" % i
                base = base.replace("\x00", "").replace("/", "_").replace("\\", "_")
                open(os.path.join(outdir, base + ".bin"), "wb").write(data[s:e])
            print(f["name"], f["sizes"])
    else:
        print("APKF ver=0x%08X flag=%d bool=0x%08X comps=%d tables=%d files=%d" % (
            a.ver, a.flagf, a.boolf, len(a.comps), len(a.headers), len(a.files)))
        print("components:", [(c["type"][::-1], c["dsz"]) for c in a.comps])
        print("file tables:", list(zip(a.fourcc, [h["nfh"] for h in a.headers])))
        for f in a.files:
            print("%-40s %-5s hash=%08X sizes=%s" % (
                f["name"], f["hdr"]["type"].to_bytes(4, "big")[::-1].decode("latin1", "replace"),
                f["hash"], f["sizes"]))


if __name__ == "__main__":
    main(sys.argv)
