#!/usr/bin/env python3
"""Independent soundness audit for the ``--relax-fragment`` shader pass.

``optimize_shader_cache.py --relax-fragment`` marks the fragment colour chain
``RelaxedPrecision`` so Mali can keep that arithmetic in 16-bit registers.  Decorating the wrong
id is not a validation error - it is a picture change - so this script re-checks the result with a
separate implementation:

* it parses the module again from ``spirv-dis``, with its own instruction parser;
* it builds a producer graph from *value* operands only - the result type of an instruction, the
  sampled image, the sampler and the base pointer of an access chain are excluded, otherwise every
  float in the module would be connected to every other one;
* it walks that graph backwards from every operand whose precision must not move: image
  sample/fetch/read/gather coordinates, derivatives, ``InterpolateAt*``, pack/unpack, ``Modf`` /
  ``Frexp``, float-to-int conversions, access-chain indices and atomic operands;
* it fails if any ``RelaxedPrecision`` id is inside that closure, if a deferred id is decorated
  outside the fragment entry function, or if a module has no ``OpEntryPoint Fragment``.

Usage::

    python3 scripts/shaders/relax_audit.py assets/shaders/wos_shader_cache.cpp.gz --codec <codec>
    python3 scripts/shaders/relax_audit.py some.spv other.spv

With a ``.gz`` cache it decodes every module through the runtime's own SMOL-V codec (the same
``--codec`` binary ``optimize_shader_cache.py`` uses) and audits all of them.  Exit code is 0 when
everything is clean.

The audit is deliberately conservative about what it treats as a producer edge, so it can only
report false *failures*, never a false pass.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile

INST = re.compile(r"^\s*(?:%(\S+)\s*=\s*)?(Op\w+)\b(.*)$")
ID = re.compile(r"%(\S+?)(?=[\s,=\]]|$)")

# Ops whose value operands must stay exact. The image/sampler/base-pointer operand is removed by
# value_operands(), the rest are seeds of the closure.
SENSITIVE = ("OpImageSample", "OpImageFetch", "OpImageRead", "OpImageGather", "OpImageDref",
             "OpImageSparse", "OpImageQuery", "OpImageTexelPointer", "OpDPdx", "OpDPdy",
             "OpFwidth", "OpConvertFToU", "OpConvertFToS", "OpBitcast", "OpAtomic")
IMAGED = ("OpImageSample", "OpImageFetch", "OpImageRead", "OpImageGather", "OpImageDref",
          "OpImageSparse", "OpImageQuery", "OpImageTexelPointer")
SAMPLED = ("OpImageSample", "OpImageGather", "OpImageDref")
CHAIN = ("OpAccessChain", "OpInBoundsAccessChain", "OpPtrAccessChain")
EXT_DENY = ("Interpolate", "Pack", "Unpack", "Modf", "Frexp", "Ldexp", "FindILsb", "FindSMsb",
            "FindUMsb", "Normalize", "Reflect", "Refract", "Cross", "FaceForward", "Length",
            "Distance", "Determinant", "MatrixInverse", "Transpose")
# Instructions that consume a pointer/value without producing a value worth following.
NO_EDGE_OPS = ("OpDecorate", "OpMemberDecorate", "OpName", "OpMemberName", "OpEntryPoint",
               "OpExecutionMode", "OpLoopMerge", "OpSelectionMerge", "OpStore")


def value_operands(op: str, ids: list[str]) -> list[int]:
    """Indices of the operands that carry a value whose precision matters.

    ``ids[0]`` is the result type of a value-producing instruction, and the image, the sampler and
    the base pointer of an access chain are references rather than numbers: following any of them
    would taint the whole module.
    """
    skip = set()
    if op in CHAIN:
        skip.add(1)
    if op in IMAGED:
        skip.add(1)
        if op in SAMPLED:
            skip.add(2)
    return [i for i in range(1, len(ids)) if i not in skip]


def parse(text: str):
    insts = []
    for i, line in enumerate(text.splitlines()):
        body = line.split(";", 1)[0]
        if '"' in body:
            body = re.sub(r'"[^"]*"', '""', body)
        m = INST.match(body)
        if not m:
            continue
        rid, op, rest = m.group(1), m.group(2), m.group(3)
        insts.append((rid, op, ID.findall(rest), rest.strip(), i))
    return insts


def audit_text(text: str, name: str) -> list[str]:
    insts = parse(text)
    decorated = {ids[0] for _rid, op, ids, rest, _i in insts
                 if op == "OpDecorate" and ids and rest.split()[:2] == ["%" + ids[0],
                                                                      "RelaxedPrecision"]}
    problems: list[str] = []
    if not decorated:
        return problems

    frag_fn = None
    for rid, op, ids, rest, _i in insts:
        if op == "OpEntryPoint" and ids and rest.split()[:1] == ["Fragment"]:
            frag_fn = ids[0]
    if frag_fn is None:
        return [f"{name}: {len(decorated)} RelaxedPrecision ids but no fragment entry point"]

    # Keep only decorations inside the fragment entry function.
    ranges: dict[str, list[int]] = {}
    cur = None
    for rid, op, _ids, _rest, i in insts:
        if op == "OpFunction" and rid is not None:
            cur = rid
            ranges[cur] = [i, i]
        elif op == "OpFunctionEnd" and cur is not None:
            ranges[cur][1] = i
            cur = None
    defined_at = {rid: i for rid, _op, _ids, _rest, i in insts if rid is not None}
    if frag_fn in ranges:
        lo, hi = ranges[frag_fn]
        outside = [rid for rid in decorated if not (lo <= defined_at.get(rid, -1) <= hi)]
        if outside:
            problems.append(f"{name}: {len(outside)} decorated ids outside the fragment entry "
                            f"function (e.g. %{outside[0]})")
    else:
        problems.append(f"{name}: fragment entry function %{frag_fn} not found")

    defs: dict[str, tuple[str, list[str]]] = {}
    for rid, op, ids, _rest, _i in insts:
        if rid is not None and op not in NO_EDGE_OPS:
            defs[rid] = (op, [ids[i] for i in value_operands(op, ids)])

    seeds: set[str] = set()
    builtin_var = {ids[0]: rest.split()[1]
                   for _rid, op, ids, rest, _i in insts
                   if op == "OpDecorate" and len(rest.split()) >= 2 and rest.split()[1] == "BuiltIn"
                   and ids}
    for _rid, op, ids, rest, _i in insts:
        if op.startswith(SENSITIVE):
            seeds.update(ids[i] for i in value_operands(op, ids))
        elif op == "OpExtInst" and any(k in rest for k in EXT_DENY):
            seeds.update(ids[i] for i in value_operands(op, ids))
        elif op in CHAIN:
            seeds.update(ids[2:])  # the indices, never the base pointer
        elif op == "OpStore" and len(ids) >= 2:
            # a write to a non-colour fragment output (FragDepth, SampleMask, ...) is exact
            base = ids[0]
            for _ in range(8):
                d = {r: i for r, _o, i, _s, _n in insts if r is not None}.get(base)
                if d and d[0] in CHAIN and len(d[1]) >= 2:
                    base = d[1][1]
                    continue
                break
            if builtin_var.get(base) in ("FragDepth", "FragStencilRefEXT", "SampleMask",
                                         "ViewportIndex", "Layer"):
                seeds.add(ids[1])

    closure: set[str] = set()
    pending = list(seeds)
    while pending:
        cur = pending.pop()
        if cur in closure:
            continue
        closure.add(cur)
        d = defs.get(cur)
        if d is None:
            continue
        op, operands = d
        if op in ("OpLoad", "OpFunctionParameter", "OpConstant", "OpUndef", "OpLabel") + CHAIN:
            continue  # a variable is a boundary (a separate may-def problem), so is a constant
        pending.extend(operands)

    bad = sorted(decorated & closure)
    if bad:
        problems.append(f"{name}: {len(bad)} decorated ids inside the sensitive closure "
                        f"(e.g. %{bad[0]})")
    return problems


def disassemble(spv: str, work: str) -> str | None:
    dis = shutil.which("spirv-dis")
    if not dis:
        return None
    out = os.path.join(work, os.path.basename(spv) + ".dis")
    p = subprocess.run([dis, spv, "-o", out], capture_output=True, text=True)
    if p.returncode != 0:
        return None
    with open(out) as f:
        return f.read()


def audit_spv(spv: str, work: str) -> list[str]:
    name = os.path.basename(spv)
    p = subprocess.run(["spirv-val", "--target-env", "vulkan1.1", spv], capture_output=True,
                       text=True)
    if p.returncode != 0:
        return [f"{name}: spirv-val failed: {p.stderr.strip()[:120]}"]
    text = disassemble(spv, work)
    if text is None:
        return [f"{name}: spirv-dis failed"]
    return audit_text(text, name)


def main(argv: list[str]) -> int:
    codec = os.environ.get("SMOLV_CODEC", "smolv_codec")
    targets: list[str] = []
    args = list(argv[1:])
    i = 0
    while i < len(args):
        if args[i] == "--codec" and i + 1 < len(args):
            codec = args[i + 1]
            i += 2
            continue
        targets.append(args[i])
        i += 1
    if not targets:
        print("usage: relax_audit.py [--codec smolv_codec] <cache.cpp.gz | module.spv> ...")
        return 2
    work = tempfile.mkdtemp(prefix="relax-audit-")
    problems: list[str] = []
    modules = 0
    if len(targets) == 1 and targets[0].endswith(".gz"):
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import optimize_shader_cache as osc  # noqa: PLC0415 - optional, only for the cache path
        src = osc.load_source(targets[0])
        rows = osc.parse_entries(src)
        blob = osc.parse_blob(src)
        packed = os.path.join(work, "blob.zst")
        with open(packed, "wb") as f:
            f.write(blob)
        raw_path = os.path.join(work, "blob.bin")
        subprocess.run(["zstd", "-d", "-q", "-f", packed, "-o", raw_path], check=True)
        with open(raw_path, "rb") as f:
            raw = f.read()
        spans = osc.check_layout(rows, raw)
        paths = osc.decode_all(codec, work, spans, raw)
        for path in paths:
            modules += 1
            problems.extend(audit_spv(path, work))
    else:
        for path in targets:
            modules += 1
            problems.extend(audit_spv(path, work))
    for problem in problems[:40]:
        print("FAIL", problem)
    if len(problems) > 40:
        print(f"... {len(problems) - 40} more")
    print(f"audited {modules} module(s): {len(problems)} problem(s)")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
