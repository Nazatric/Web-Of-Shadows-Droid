#!/usr/bin/env python3
"""Offline optimiser / integrity checker for assets/shaders/wos_shader_cache.cpp.gz.

The bundled guest shader cache is a gzipped C++ file holding:

  * ``g_shaderCacheEntries[1161]``  - one 23-field row per shader
  * ``g_shaderVertexLayouts[]``     - vertex fetch records (untouched here)
  * ``g_compressedSpirvCache[]``    - ZSTD of the SMOL-V module blob
  * the three ``g_spirvCache*`` / ``g_shaderCacheEntryCount`` constants

The blob is a sequence of SMOL-V modules referenced by (offset, size) pairs in
the entry table.  Older packs left 191 modules orphaned (nothing points at
them): they still cost decompression time, RAM and APK size.

This tool:

  1. verifies every referenced span is inside the blob and that no two spans
     overlap (a corrupted table would otherwise read another shader's bytes);
  2. decodes each unique SMOL-V module to SPIR-V with ``tools/smolv_codec``
     (the same smolv.cpp the runtime decodes with);
  3. runs ``spirv-opt -O`` (target Vulkan 1.1) and ``spirv-val`` on every
     module; a module that fails either step keeps its original bytes;
  4. re-encodes the optimised module and keeps it only when it is smaller;
  5. drops the orphaned modules, repacks the blob contiguously, rewrites the
     entry offsets/sizes and the blob/compressed size constants;
  6. re-decodes and re-validates 100% of the new blob before writing.

Usage (from the repository root):

    # check the shipped cache only (CI gate; no spirv-opt needed)
    python3 scripts/shaders/optimize_shader_cache.py --verify

    # rebuild the cache with optimised modules
    python3 scripts/shaders/optimize_shader_cache.py --codec build/smolv_codec

The codec binary is built from tools/smolv_codec.cpp + third_party/smolv:

    c++ -std=c++17 -O2 -I third_party/smolv tools/smolv_codec.cpp \
        third_party/smolv/smolv.cpp -o build/smolv_codec
"""

from __future__ import annotations

import argparse
import concurrent.futures
import gzip
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CACHE_GZ = os.path.join(ROOT, "assets", "shaders", "wos_shader_cache.cpp.gz")

SMOL_MAGIC = 0x534D4F4C  # "SMOL" little-endian

# (offset field, size field) for the four module families of an entry.
FAMILIES = ((3, 4), (13, 14), (17, 18), (21, 22))

ENTRY_RE = re.compile(r"ShaderCacheEntry g_shaderCacheEntries\[\] = \{(.*?)\n\};", re.S)
BLOB_RE = re.compile(r"const uint8_t g_compressedSpirvCache\[\] = \{(.*?)\};", re.S)


def fail(msg: str) -> None:
    print(f"error: {msg}", file=sys.stderr)
    raise SystemExit(1)


def load_source(path: str) -> str:
    with gzip.open(path, "rt") as f:
        return f.read()


def parse_entries(src: str) -> list[list[int]]:
    m = ENTRY_RE.search(src)
    if not m:
        fail("g_shaderCacheEntries[] not found")
    rows: list[list[int]] = []
    for line in m.group(1).strip().splitlines():
        line = line.strip().rstrip(",")
        if not line:
            continue
        row = [int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+|\d+", line)]
        if len(row) != 23:
            fail(f"entry row with {len(row)} fields: {line[:80]}")
        rows.append(row)
    if not rows:
        fail("entry table is empty")
    return rows


def parse_blob(src: str) -> bytes:
    m = BLOB_RE.search(src)
    if not m:
        fail("g_compressedSpirvCache[] not found")
    body = re.sub(r"\s+", "", m.group(1))
    if not body:
        return b""
    return bytes(int(x) for x in body.split(",") if x)


def parse_const(src: str, name: str) -> int:
    m = re.search(rf"const size_t {name} = (\d+);", src)
    if not m:
        fail(f"const size_t {name} not found")
    return int(m.group(1))


def spans_of(rows: list[list[int]]) -> dict[tuple[int, int], None]:
    """Unique (offset, size) spans referenced by the table, in table order."""
    spans: dict[tuple[int, int], None] = {}
    for row in rows:
        for off_field, size_field in FAMILIES:
            off, size = row[off_field], row[size_field]
            if size:
                spans[(off, size)] = None
    return spans


def check_layout(rows: list[list[int]], blob: bytes) -> list[tuple[int, int]]:
    """Return the referenced spans sorted by offset; abort on bad geometry."""
    spans = sorted(spans_of(rows))
    blob_len = len(blob)
    end = 0
    for off, size in spans:
        if off + size > blob_len:
            fail(f"span at {off}+{size} runs past the {blob_len}-byte blob")
        if off < end:
            fail(f"span at {off}+{size} overlaps the previous span (ends at {end})")
        if blob[off : off + 4] != struct.pack("<I", SMOL_MAGIC):
            fail(f"span at {off} does not start with SMOL-V magic")
        end = off + size
    return spans


def run(cmd: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def codec(codec_path: str, mode: str, work: str, items: list[tuple[str, str]]) -> None:
    """Run one batch decode/encode through tools/smolv_codec."""
    if not items:
        return
    list_path = os.path.join(work, f"codec-{mode}.txt")
    with open(list_path, "w") as f:
        for src, dst in items:
            f.write(f"{src}\t{dst}\n")
    p = run([codec_path, mode, list_path])
    if p.stdout.strip():
        print(f"  {p.stdout.strip()}")
    if p.returncode != 0:
        print(p.stderr.strip()[:2000], file=sys.stderr)
        fail(f"smolv_codec {mode} failed")


def spirv_opt(opt: str, src: str, dst: str) -> bool:
    p = run([opt, "-O", "--target-env=vulkan1.1", src, "-o", dst])
    return p.returncode == 0 and os.path.getsize(dst) > 0


def spirv_val(val: str, path: str) -> tuple[bool, str]:
    p = run([val, "--target-env", "vulkan1.1", path])
    return p.returncode == 0, p.stderr.strip()


def decode_all(codec_path: str, work: str, spans: list[tuple[int, int]], blob: bytes) -> list[str]:
    paths: list[str] = []
    items: list[tuple[str, str]] = []
    for i, (off, size) in enumerate(spans):
        src = os.path.join(work, f"m{i:05d}.smolv")
        dst = os.path.join(work, f"m{i:05d}.spv")
        with open(src, "wb") as f:
            f.write(blob[off : off + size])
        paths.append(dst)
        items.append((src, dst))
    codec(codec_path, "decode", work, items)
    missing = [p for p in paths if not os.path.exists(p) or os.path.getsize(p) == 0]
    if missing:
        fail(f"{len(missing)} referenced modules did not decode (first: {missing[0]})")
    return paths


def verify_cache(codec_path: str, val: str) -> int:
    src = load_source(CACHE_GZ)
    rows = parse_entries(src)
    blob = parse_blob(src)
    declared_comp = parse_const(src, "g_spirvCacheCompressedSize")
    declared_decomp = parse_const(src, "g_spirvCacheDecompressedSize")
    count = parse_const(src, "g_shaderCacheEntryCount")

    print(f"entries: {len(rows)} (declared {count})")
    if len(rows) != count:
        fail("entry count does not match g_shaderCacheEntryCount")
    if len(blob) != declared_comp:
        fail(f"compressed blob is {len(blob)} bytes, constant says {declared_comp}")

    zstd = shutil.which("zstd")
    if not zstd:
        fail("zstd is required to verify the decompressed blob size")
    with tempfile.TemporaryDirectory(prefix="wos-sc-verify-") as tmp:
        packed = os.path.join(tmp, "blob.zst")
        with open(packed, "wb") as f:
            f.write(blob)
        raw = os.path.join(tmp, "blob.bin")
        p = run([zstd, "-d", "-q", "-f", packed, "-o", raw])
        if p.returncode != 0:
            fail(f"zstd failed: {p.stderr.strip()}")
        blob = open(raw, "rb").read()
    if len(blob) != declared_decomp:
        fail(f"decompressed blob is {len(blob)} bytes, constant says {declared_decomp}")

    spans = check_layout(rows, blob)
    referenced = sum(size for _, size in spans)
    print(f"blob: {len(blob)} bytes, {len(spans)} referenced modules, {referenced} bytes referenced")
    if referenced != len(blob):
        print(f"note: {len(blob) - referenced} bytes are orphaned (not referenced by any entry)")

    with tempfile.TemporaryDirectory(prefix="wos-sc-val-") as tmp:
        paths = decode_all(codec_path, tmp, spans, blob)
        bad = 0
        for i, path in enumerate(paths):
            ok, err = spirv_val(val, path)
            if not ok:
                bad += 1
                if bad <= 10:
                    print(f"  invalid module {i}: {err[:300]}", file=sys.stderr)
        if bad:
            fail(f"spirv-val rejected {bad}/{len(paths)} modules")
        print(f"spirv-val: {len(paths)}/{len(paths)} modules valid")
    return 0


def optimise(codec_path: str, opt: str, val: str, jobs: int, keep_opt: bool) -> int:
    src = load_source(CACHE_GZ)
    rows = parse_entries(src)
    blob = parse_blob(src)

    zstd = shutil.which("zstd")
    if not zstd:
        fail("zstd is required to unpack the blob")
    with tempfile.TemporaryDirectory(prefix="wos-sc-work-") as work:
        packed = os.path.join(work, "blob.zst")
        with open(packed, "wb") as f:
            f.write(blob)
        raw = os.path.join(work, "blob.bin")
        p = run([zstd, "-d", "-q", "-f", packed, "-o", raw])
        if p.returncode != 0:
            fail(f"zstd failed: {p.stderr.strip()}")
        blob = open(raw, "rb").read()

        spans = check_layout(rows, blob)
        referenced = sum(size for _, size in spans)
        print(
            f"in: {len(blob)} bytes, {len(spans)} modules, {referenced} bytes referenced, "
            f"{len(blob) - referenced} orphaned"
        )

        paths = decode_all(codec_path, work, spans, blob)

        def work_one(i: int):
            """Optimise module i; return (index, bytes-or-None, note)."""
            spv = paths[i]
            opt_path = os.path.join(work, f"m{i:05d}.opt.spv")
            if not spirv_opt(opt, spv, opt_path):
                return i, None, "spirv-opt failed"
            ok, err = spirv_val(val, opt_path)
            if not ok:
                return i, None, f"spirv-val failed: {err[:160]}"
            smolv_path = os.path.join(work, f"m{i:05d}.opt.smolv")
            p = run([codec_path, "encode", _write_single(work, i, opt_path)])
            if p.returncode != 0 or not os.path.exists(smolv_path):
                return i, None, "smolv encode failed"
            with open(smolv_path, "rb") as f:
                data = f.read()
            if not data or len(data) >= spans[i][1]:
                return i, None, "no size win"
            return i, data, None

        optimized: dict[int, bytes] = {}
        notes: dict[str, int] = {}
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            for i, data, note in pool.map(work_one, range(len(spans))):
                if data is None:
                    notes[note] = notes.get(note, 0) + 1
                else:
                    optimized[i] = data
                if (i + 1) % 400 == 0:
                    print(f"  optimised {i + 1}/{len(spans)}")
        print(f"  optimised {len(optimized)}/{len(spans)} modules", end="")
        if notes:
            print("  (" + ", ".join(f"{k}: {v}" for k, v in sorted(notes.items())) + ")", end="")
        print()

        # Repack: keep the original order, drop orphans, substitute optimised modules.
        new_offsets: dict[int, int] = {}
        chunks: list[bytes] = []
        cursor = 0
        for i, (off, size) in enumerate(spans):
            data = optimized.get(i)
            if data is None:
                data = blob[off : off + size]
            new_offsets[i] = cursor
            chunks.append(data)
            cursor += len(data)
        new_blob = b"".join(chunks)

        span_index = {span: i for i, span in enumerate(spans)}
        new_rows: list[list[int]] = []
        for row in rows:
            row = list(row)
            for off_field, size_field in FAMILIES:
                off, size = row[off_field], row[size_field]
                if not size:
                    continue
                i = span_index[(off, size)]
                row[off_field] = new_offsets[i]
                row[size_field] = len(optimized.get(i, blob[off : off + size]))
            new_rows.append(row)

        # Validate the repacked blob end-to-end before touching the repository.
        new_spans = check_layout(new_rows, new_blob)
        if len(new_spans) != len(spans):
            fail("repack changed the number of referenced modules")
        re_dir = os.path.join(work, "re")
        os.makedirs(re_dir, exist_ok=True)
        val_paths = decode_all(codec_path, re_dir, new_spans, new_blob)
        bad = 0
        for i, path in enumerate(val_paths):
            ok, err = spirv_val(val, path)
            if not ok:
                bad += 1
                if bad <= 10:
                    print(f"  repacked module {i} invalid: {err[:300]}", file=sys.stderr)
        if bad:
            fail(f"spirv-val rejected {bad}/{len(val_paths)} repacked modules")
        print(f"repacked: {len(new_blob)} bytes, spirv-val {len(val_paths)}/{len(val_paths)} valid")

        # Encode the new blob and the new C++ source.
        new_raw = os.path.join(work, "blob-new.bin")
        with open(new_raw, "wb") as f:
            f.write(new_blob)
        zst = os.path.join(work, "blob-new.zst")
        p = run([zstd, "-19", "--no-check", "-q", "-f", "-o", zst, new_raw])
        if p.returncode != 0:
            fail(f"zstd compression failed: {p.stderr.strip()[:300]}")
        compressed = open(zst, "rb").read()
        old_compressed = parse_const(src, "g_spirvCacheCompressedSize")

        cpp = render_source(src, new_rows, compressed, len(new_blob))
        out_dir = tempfile.mkdtemp(prefix="wos-sc-out-")
        cpp_path = os.path.join(out_dir, "wos_shader_cache.cpp")
        with open(cpp_path, "w") as f:
            f.write(cpp)
        gz_path = os.path.join(out_dir, "wos_shader_cache.cpp.gz")
        with open(cpp_path, "rb") as f:
            raw_cpp = f.read()
        with open(gz_path, "wb") as f:
            with gzip.GzipFile(filename="", mode="wb", fileobj=f, compresslevel=9, mtime=0) as gz:
                gz.write(raw_cpp)

        print(
            f"result: blob {len(blob)} -> {len(new_blob)} bytes "
            f"({100.0 * (1 - len(new_blob) / len(blob)):.1f}% smaller), "
            f"zstd {old_compressed} -> {len(compressed)} bytes, "
            f"cpp.gz {os.path.getsize(gz_path)} bytes"
        )
        print(f"staged: {gz_path}")
        if keep_opt:
            shutil.copyfile(gz_path, CACHE_GZ)
            print(f"wrote: {CACHE_GZ}")
        else:
            print("dry run: pass --write to replace the repository cache")
    return 0


def _write_single(work: str, i: int, path: str) -> str:
    list_path = os.path.join(work, f"enc-{i:05d}.txt")
    with open(list_path, "w") as f:
        f.write(f"{path}\t{os.path.join(work, f'm{i:05d}.opt.smolv')}\n")
    return list_path


def render_source(src: str, rows: list[list[int]], compressed: bytes, decompressed: int) -> str:
    entry_lines = []
    for row in rows:
        # Keep the generated source's spelling: hash and specialization mask are hex,
        # everything else decimal.
        fields = [f"0x{row[0]:X}"] + [str(v) for v in row[1:10]] + [f"0x{row[10]:X}"] + \
                 [str(v) for v in row[11:]]
        entry_lines.append("\t{ " + ", ".join(fields) + " },")
    entries = "\n".join(entry_lines)
    out = ENTRY_RE.sub(lambda m: "ShaderCacheEntry g_shaderCacheEntries[] = {\n" + entries + "\n};", src, count=1)

    body_parts = [str(b) for b in compressed]
    blob_body = ",".join(body_parts)
    out = BLOB_RE.sub(lambda m: "const uint8_t g_compressedSpirvCache[] = {" + blob_body + "};", out, count=1)
    out = re.sub(r"const size_t g_spirvCacheCompressedSize = \d+;",
                 f"const size_t g_spirvCacheCompressedSize = {len(compressed)};", out, count=1)
    out = re.sub(r"const size_t g_spirvCacheDecompressedSize = \d+;",
                 f"const size_t g_spirvCacheDecompressedSize = {decompressed};", out, count=1)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--verify", action="store_true", help="only validate the shipped cache (CI gate)")
    ap.add_argument("--codec", default=os.path.join(ROOT, "build", "smolv_codec"),
                    help="path to the built smolv_codec binary")
    ap.add_argument("--spirv-opt", default="spirv-opt")
    ap.add_argument("--spirv-val", default="spirv-val")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2)))
    ap.add_argument("--no-optimize", action="store_true",
                    help="only drop orphaned modules, do not run spirv-opt")
    ap.add_argument("--write", action="store_true", help="replace assets/shaders/wos_shader_cache.cpp.gz")
    args = ap.parse_args()

    if not os.path.exists(args.codec):
        fail(f"smolv_codec not found at {args.codec} (see the docstring for the build command)")
    if args.verify:
        return verify_cache(args.codec, args.spirv_val)
    if not args.no_optimize:
        for tool in (args.spirv_opt, args.spirv_val):
            if not shutil.which(tool):
                fail(f"{tool} not found on PATH (apt install spirv-tools)")
    return optimise(args.codec, args.spirv_opt, args.spirv_val, args.jobs, args.write)


if __name__ == "__main__":
    raise SystemExit(main())
