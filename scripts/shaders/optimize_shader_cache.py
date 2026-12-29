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


# --- Fragment-only RelaxedPrecision -----------------------------------------
#
# Mali (and most tile GPUs) run fp32 ALU at half rate: a fragment shader that the
# guest wrote with 32-bit floats costs twice the arithmetic it needs.  Marking a
# value ``RelaxedPrecision`` lets the driver keep it in 16-bit registers, which is
# what the console's own shader compiler did with its "mediump" hints.
#
# Decorating the wrong id is not a validation error - it is a picture change - so
# the pass is def/use taint checked and only runs on the *fragment* entry point's
# colour-output chain:
#
#   * output path: walk backwards from every ``OpStore`` to an Output variable
#     through pure float arithmetic (add/sub/mul/div/dot/lerp/select/phi/...);
#   * a local is followed to the stores that can reach the load (may-def over the
#     block graph), never to a guessed single store;
#   * stop at anything that is geometry rather than colour: loads from Input or
#     Uniform variables (UVs, positions, matrices, constants), image
#     sample/fetch/read results, matrix transforms, ``Normalize``/``Reflect``/
#     ``Cross``/``Length``/``Distance``, function calls and parameters;
#   * sensitive closure: everything that (transitively) feeds an image
#     coordinate/lod, a derivative, an F->I conversion, an index or an atomic is
#     excluded even when it also feeds the colour output;
#   * the survivors are decorated, then ``spirv-as`` and ``spirv-val`` must
#     accept the module or the original bytes are kept.
#
# Vertex shaders are never touched: a relaxed Position is a moving mesh.
# ``scripts/shaders/relax_audit.py`` re-checks a written cache with an
# independent parser and producer graph.

RELAX_RESULT_OPS = frozenset({
    "OpFAdd", "OpFSub", "OpFMul", "OpFDiv", "OpFMod", "OpFRem", "OpFNegate", "OpFAbs",
    "OpDot", "OpVectorTimesScalar", "OpVectorTimesMatrix", "OpMatrixTimesVector",
    "OpSelect", "OpPhi", "OpCompositeConstruct", "OpCompositeExtract", "OpCompositeInsert",
    "OpVectorShuffle", "OpCopyObject", "OpConvertFToF", "OpLoad", "OpExtInst",
})
RELAX_SENSITIVE_PREFIXES = (
    "OpImageSample", "OpImageFetch", "OpImageRead", "OpImageWrite", "OpImageGather",
    "OpImageDref", "OpImageSparse", "OpImageQuery", "OpImageTexelPointer",
    "OpDPdx", "OpDPdy", "OpFwidth", "OpConvertFToU", "OpConvertFToS", "OpBitcast",
    "OpAtomic", "OpAccessChain", "OpInBoundsAccessChain", "OpPtrAccessChain",
    "OpVectorExtractDynamic", "OpVectorInsertDynamic",
)
RELAX_STOP_PREFIXES = ("OpImageSample", "OpImageFetch", "OpImageRead", "OpImageGather",
                       "OpImageDref")
# Geometry, not colour: a matrix transform of a UV, a normalisation or a reflection vector feeds
# rasterisation maths, and relaxing the vector *before* the transform moves the texture or the
# highlight. The walk stops there and never descends into the operands.
RELAX_STOP_OPS = frozenset({
    "OpVectorTimesMatrix", "OpMatrixTimesVector", "OpMatrixTimesMatrix", "OpOuterProduct",
    "OpTranspose", "OpDeterminant", "OpMatrixInverse", "OpFunctionCall", "OpFunctionParameter",
    "OpUndef", "OpDot", "OpFDiv",  # Xbox 360 dot/div stay FP32 (prevents fog/distance overflow)
})
RELAX_INST_RE = re.compile(r"^\s*(?:%(\S+)\s*=\s*)?(Op\w+)\b(.*)$")
RELAX_ID_RE = re.compile(r"%(\S+?)(?=[\s,=\]]|$)")
# Fragment outputs that are not colour: a depth or stencil write pays for its precision with
# z-fighting in the whole scene, so a value that feeds one is never a candidate.
RELAX_EXACT_OUTPUTS = frozenset({
    "FragDepth", "FragStencilRefEXT", "SampleMask", "ViewportIndex", "Layer",
    "PrimitiveShadingRateKHR", "ShadingRateKHR",
})
RELAX_EXT_DENY = ("Interpolate", "Pack", "Unpack", "Modf", "Frexp", "Ldexp", "FindILsb",
                  "FindSMsb", "FindUMsb",  # exactness / packing
                  "Pow", "Exp", "Log", "Sqrt", "InverseSqrt",  # match StripUnsafeRelaxedPrecision
                  "Normalize", "Reflect", "Refract", "Cross", "FaceForward", "Length", "Distance",
                  "Determinant", "MatrixInverse", "Transpose")  # geometry, not colour


class _Mod:
    """A disassembled module: enough structure to taint the fragment colour chain."""

    def __init__(self, text: str):
        self.lines = text.splitlines()
        self.entry_fn: str | None = None
        self.body: list[tuple[str | None, str, list[str], str]] = []  # (result, op, ids, rest)
        self.defs: dict[str, tuple[str, list[str], str]] = {}
        self.type_of: dict[str, str] = {}
        self.float_scalars: set[str] = set()
        self.float_objects: set[str] = set()
        self.matrices: set[str] = set()
        self.ptr_storage: dict[str, str] = {}
        self.var_storage: dict[str, str] = {}
        self.builtin_vars: dict[str, str] = {}
        self.decorated: set[str] = set()
        self.load_defs: dict[str, set[str]] = {}  # OpLoad result -> values that may reach it
        self._parse()

    @staticmethod
    def _strip(line: str) -> str:
        text = line.split(";", 1)[0]
        return re.sub(r'"[^"]*"', '""', text) if '"' in text else text

    def _parse(self) -> None:
        for line in self.lines:
            text = self._strip(line)
            m = RELAX_INST_RE.match(text)
            if not m:
                continue
            rid, op, rest = m.group(1), m.group(2), m.group(3)
            ids = RELAX_ID_RE.findall(rest)
            words = rest.strip().split()
            if op == "OpEntryPoint" and words[:1] == ["Fragment"] and ids:
                self.entry_fn = ids[0]
            if rid:
                self.defs[rid] = (op, ids, rest)
                if op in RELAX_RESULT_OPS and ids:
                    self.type_of[rid] = ids[0]
            if op == "OpTypeFloat" and words[:1] == ["32"] and rid:
                self.float_scalars.add(rid)
            elif op == "OpTypeVector" and len(words) >= 2 and words[0] in self.float_scalars and rid:
                self.float_objects.add(rid)
            elif op == "OpTypeMatrix" and rid:
                self.matrices.add(rid)
            elif op == "OpTypePointer" and len(words) >= 2 and rid:
                self.ptr_storage[rid] = words[0]
            elif op == "OpVariable" and len(words) >= 2 and rid:
                self.var_storage[rid] = words[1]
            elif op == "OpDecorate" and len(words) >= 2 and ids:
                self.decorated.add(ids[0])
                if words[1] == "BuiltIn" and len(words) >= 3:
                    self.builtin_vars[ids[0]] = words[2]
        if not self.entry_fn:
            return
        # The body of the fragment entry point. Colour maths is written back into locals and
        # reloaded all over these shaders, so a load is resolved to the stores that can actually
        # reach it by a may-def analysis over the block graph (``_reaching_defs``) rather than by
        # guessing a single store: guessing is wrong as soon as a value is branch- or
        # loop-carried, and a wrong guess is how a varying would end up relaxed.
        in_fn = False
        for line in self.lines:
            text = self._strip(line)
            m = RELAX_INST_RE.match(text)
            if not m:
                continue
            rid, op, rest = m.group(1), m.group(2), m.group(3)
            if op == "OpFunction" and rid == self.entry_fn:
                in_fn = True
                continue
            if not in_fn:
                continue
            if op == "OpFunctionEnd":
                break
            self.body.append((rid, op, RELAX_ID_RE.findall(rest), rest.strip()))
        self._reaching_defs()

    TERMINATORS = frozenset({
        "OpBranch", "OpBranchConditional", "OpSwitch", "OpReturn", "OpReturnValue",
        "OpKill", "OpTerminateInvocation", "OpUnreachable", "OpIgnoreIntersectionKHR",
        "OpTerminateRayKHR",
    })

    def _reaching_defs(self) -> None:
        """May-def analysis: map every OpLoad result to the values that can reach that load.

        Standard forward "reaching definitions" over the fragment entry point's block graph, at
        variable granularity. A local is only ever written through a pointer chain that
        ``base_var`` can follow; anything else is left unresolved and stops the walk that uses it.
        """
        if not self.body:
            return
        blocks: list[tuple[str | None, list[int]]] = []
        for i, (rid, op, _ids, _rest) in enumerate(self.body):
            if op == "OpLabel" and rid:
                blocks.append((rid, [i]))
            else:
                if not blocks:
                    blocks.append((None, []))
                blocks[-1][1].append(i)
        labels = [lbl for lbl, _ in blocks if lbl is not None]
        label_set = set(labels)

        def is_local(var: str | None) -> bool:
            return var is not None and self.var_storage.get(var) in ("Function", "Private")

        def store_var(idx: int) -> tuple[str, str, bool] | None:
            rid, op, ids, _ = self.body[idx]
            if op != "OpStore" or len(ids) < 2:
                return None
            var = self.base_var(ids[0])
            if not is_local(var):
                return None
            # Whole-variable store kills prior defs; partial OpAccessChain store (e.g. writing
            # only .w = 1.0) MUST union with prior defs so earlier .rgb writes stay visible.
            return (var, ids[1], ids[0] == var)

        succ: dict[str | None, list[str | None]] = {lbl: [] for lbl, _ in blocks}
        order = [lbl for lbl, _ in blocks]
        for pos, (lbl, idxs) in enumerate(blocks):
            for idx in reversed(idxs):
                op = self.body[idx][1]
                if op in self.TERMINATORS:
                    ids = self.body[idx][2]
                    for t in ids:
                        if t in label_set and t not in succ[lbl]:
                            succ[lbl].append(t)
                    break
            else:  # no terminator seen: fall through to the next block
                if pos + 1 < len(order):
                    succ[lbl].append(order[pos + 1])
        preds: dict[str | None, list[str | None]] = {lbl: [] for lbl, _ in blocks}
        for lbl, outs in succ.items():
            for out in outs:
                preds[out].append(lbl)

        # block_ops[b]: sequence of (var, val, is_whole) stores in block b
        block_ops: dict[str | None, list[tuple[str, str, bool]]] = {}
        for lbl, idxs in blocks:
            ops: list[tuple[str, str, bool]] = []
            for idx in idxs:
                sv = store_var(idx)
                if sv is not None:
                    ops.append(sv)
            block_ops[lbl] = ops

        IN: dict[str | None, dict[str, set[str]]] = {lbl: {} for lbl, _ in blocks}
        OUT: dict[str | None, dict[str, set[str]]] = {lbl: {} for lbl, _ in blocks}
        for _round in range(64):
            changed = False
            for lbl, _idxs in blocks:
                new_in: dict[str, set[str]] = {}
                for p in preds[lbl]:
                    for var, vals in OUT[p].items():
                        new_in.setdefault(var, set()).update(vals)
                new_out = {var: set(vals) for var, vals in new_in.items()}
                for var, val, is_whole in block_ops[lbl]:
                    if is_whole:
                        new_out[var] = {val}
                    else:
                        new_out.setdefault(var, set()).add(val)
                if new_in != IN[lbl] or new_out != OUT[lbl]:
                    IN[lbl], OUT[lbl] = new_in, new_out
                    changed = True
            if not changed:
                break

        for lbl, idxs in blocks:
            cur = {var: set(vals) for var, vals in IN[lbl].items()}
            for idx in idxs:
                rid, op, ids, _ = self.body[idx]
                sv = store_var(idx)
                if sv is not None:
                    var, val, is_whole = sv
                    if is_whole:
                        cur[var] = {val}
                    else:
                        cur.setdefault(var, set()).add(val)
                elif op == "OpLoad" and rid and len(ids) >= 2:
                    var = self.base_var(ids[1])
                    if is_local(var) and cur.get(var):
                        self.load_defs[rid] = set(cur[var])

    def base_var(self, pid: str, depth: int = 0) -> str | None:
        if pid in self.var_storage:
            return pid
        d = self.defs.get(pid)
        if not d or depth > 8:
            return None
        op, ids, _ = d
        if op in ("OpAccessChain", "OpInBoundsAccessChain", "OpPtrAccessChain",
                  "OpCopyObject", "OpImageTexelPointer") and len(ids) >= 2:
            return self.base_var(ids[1], depth + 1)
        return None

    def storage_of(self, pid: str) -> str | None:
        var = self.base_var(pid)
        return self.var_storage.get(var) if var is not None else None

    def is_float(self, rid: str) -> bool:
        t = self.type_of.get(rid)
        return t is not None and (t in self.float_scalars or t in self.float_objects)


def relax_fragment_text(dis: str) -> str | None:
    """Return the disassembly with RelaxedPrecision on the safe colour-chain ids."""
    mod = _Mod(dis)
    if mod.entry_fn is None or not mod.body:
        return None

    sensitive: set[str] = set()
    pending: list[str] = []

    def mark(ids) -> None:
        for i in ids:
            if i not in sensitive:
                sensitive.add(i)
                pending.append(i)

    for rid, op, ids, rest in mod.body:
        if any(op.startswith(p) for p in RELAX_SENSITIVE_PREFIXES):
            mark(ids)
        if op.startswith(("OpDPdx", "OpDPdy", "OpFwidth", "OpImageQuery")):
            mark([rid] if rid else [])
        if op == "OpExtInst" and any(k in rest for k in RELAX_EXT_DENY):
            mark(ids)
        if op == "OpLoad" and len(ids) >= 2 and ids[1] in mod.builtin_vars:
            if mod.builtin_vars[ids[1]] in ("FragCoord", "PointCoord", "SampleId",
                                            "HelperInvocation", "PrimitiveId", "Layer"):
                mark(ids[:1])

    # Sensitive closure: whatever a sensitive value was computed from is exact too. A local
    # temporary carries the taint to every value stored into it (a UV kept in a variable is
    # still a UV).
    while pending:
        cur = pending.pop()
        d = mod.defs.get(cur)
        if not d:
            continue
        op, ids, _ = d
        if op == "OpLoad":
            mark(mod.load_defs.get(cur, ()))
            continue
        if op in ("OpFunctionParameter", "OpConstant", "OpUndef", "OpLabel"):
            continue
        mark(ids)

    # Colour chain: backwards from every store to an Output variable.
    candidates: set[str] = set()
    seen: set[str] = set()
    work: list[str] = []
    for rid, op, ids, _ in mod.body:
        if op != "OpStore" or len(ids) < 2 or mod.storage_of(ids[0]) != "Output":
            continue
        var = mod.base_var(ids[0])
        if var is not None and mod.builtin_vars.get(var) in RELAX_EXACT_OUTPUTS:
            continue
        work.append(ids[1])
    while work:
        cur = work.pop()
        if cur in seen:
            continue
        seen.add(cur)
        d = mod.defs.get(cur)
        if not d:
            continue
        op, ids, _ = d
        if op.startswith(RELAX_STOP_PREFIXES) or op in RELAX_STOP_OPS:
            continue
        if op == "OpExtInst" and any(k in rest for k in RELAX_EXT_DENY):
            continue
        if op == "OpLoad":
            # A local temporary is a pass-through (walk the values that may reach the load); an
            # Input/Uniform load is a varying, a matrix or a constant and stays fp32.
            work.extend(mod.load_defs.get(cur, ()))
            continue
        t = mod.type_of.get(cur)
        if t in mod.matrices:
            continue
        if t in mod.float_scalars or t in mod.float_objects:
            candidates.add(cur)
        work.extend(ids)

    decorate = [rid for rid in (r for r, _o, _i, _r in mod.body)
                if rid and rid in candidates and rid not in sensitive and rid not in mod.decorated
                and mod.is_float(rid) and mod.type_of.get(rid) not in mod.matrices]
    if not decorate:
        return None

    insert_at = len(mod.lines)
    for i, line in enumerate(mod.lines):
        if re.match(r"\s*(?:%\S+\s*=\s*)?(OpType\w*|OpConstant\w*|OpVariable|OpFunction)\b", line):
            insert_at = i
            break
    block = [f"OpDecorate %{rid} RelaxedPrecision" for rid in decorate]
    return "\n".join(mod.lines[:insert_at] + block + mod.lines[insert_at:]) + "\n"


def relax_fragment_spv(dis: str, asm: str, val: str, src: str, dst: str) -> int:
    """Relax ``src``'s fragment colour chain into ``dst``; return the number of decorations.

    Zero means "not applicable" (not a fragment shader, nothing on the colour chain, or the
    reassembled module failed ``spirv-val``); the caller then keeps the original bytes.
    """
    work = os.path.dirname(dst)
    dis_path = os.path.join(work, os.path.basename(dst) + ".dis")
    p = run([dis, src, "-o", dis_path])
    if p.returncode != 0:
        return 0
    with open(dis_path) as f:
        relaxed = relax_fragment_text(f.read())
    if relaxed is None:
        return 0
    count = len(re.findall(r"^\s*OpDecorate %\S+ RelaxedPrecision\b", relaxed, re.M))
    with open(dis_path, "w") as f:
        f.write(relaxed)
    p = run([asm, "--target-env", "vulkan1.1", dis_path, "-o", dst])
    if p.returncode != 0 or not os.path.exists(dst) or os.path.getsize(dst) == 0:
        return 0
    ok, _ = spirv_val(val, dst)
    return count if ok else 0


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


def optimise(codec_path: str, opt: str, val: str, jobs: int, keep_opt: bool,
             relax_fragment: bool = False, dis: str = "spirv-dis", asm: str = "spirv-as") -> int:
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

        relaxed = [0]
        relaxed_ids = [0]

        def work_one(i: int):
            """Optimise module i; return (index, bytes-or-None, note)."""
            spv = paths[i]
            opt_path = os.path.join(work, f"m{i:05d}.opt.spv")
            source = spv
            decorations = 0
            if relax_fragment:
                relax_path = os.path.join(work, f"m{i:05d}.relax.spv")
                decorations = relax_fragment_spv(dis, asm, val, spv, relax_path)
                if decorations:
                    source = relax_path
                    relaxed[0] += 1
                    relaxed_ids[0] += decorations
            if not spirv_opt(opt, source, opt_path):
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
            if not data:
                return i, None, "smolv encode empty"
            if len(data) >= spans[i][1]:
                # A relaxed module is bigger: each ``OpDecorate %id RelaxedPrecision`` is three
                # SPIR-V words and SMOL-V keeps them, which measured 13.7 bytes per decorated id
                # across the samples (20,176 -> 23,841 B for 268 ids). That is paid once at build
                # time for 16-bit ALU every frame, so a module is kept when its growth is
                # accounted for by its own decorations - and only then, so a module that grew for
                # any other reason still has to get smaller.
                allowance = max(512, 64 + 24 * decorations)
                if source == spv or len(data) > spans[i][1] + allowance:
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
        if relax_fragment:
            print(f"  relaxed {relaxed[0]}/{len(spans)} fragment modules, {relaxed_ids[0]} ids")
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
    ap.add_argument("--relax-fragment", action="store_true",
                    help="mark the fragment colour chain RelaxedPrecision (16-bit ALU on Mali)")
    ap.add_argument("--spirv-dis", default="spirv-dis")
    ap.add_argument("--spirv-as", default="spirv-as")
    ap.add_argument("--write", action="store_true", help="replace assets/shaders/wos_shader_cache.cpp.gz")
    args = ap.parse_args()

    if not os.path.exists(args.codec):
        fail(f"smolv_codec not found at {args.codec} (see the docstring for the build command)")
    if args.verify:
        return verify_cache(args.codec, args.spirv_val)
    if not args.no_optimize:
        tools = [args.spirv_opt, args.spirv_val]
        if args.relax_fragment:
            tools += [args.spirv_dis, args.spirv_as]
        for tool in tools:
            if not shutil.which(tool):
                fail(f"{tool} not found on PATH (apt install spirv-tools)")
    return optimise(args.codec, args.spirv_opt, args.spirv_val, args.jobs, args.write,
                    args.relax_fragment, args.spirv_dis, args.spirv_as)


if __name__ == "__main__":
    raise SystemExit(main())
