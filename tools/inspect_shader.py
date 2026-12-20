#!/usr/bin/env python3
"""Inspect the bundled Web of Shadows shader cache without third-party packages.

The cache (``assets/shaders/wos_shader_cache.cpp.gz``) is a gzipped C++ source
file containing ``ShaderCacheEntry g_shaderCacheEntries[]``, the vertex layout
table, and a Zstandard-compressed blob of SMOL-V modules.  This tool parses the
entry table, decompresses the blob, decodes SMOL-V with a small pure-Python
decoder, and reports metadata or searches modules.

Commands:
  --list                 cache summary (VS/PS modules, sizes, FP16-relaxed)
  --hash <hex_hash>      exact metadata + disassembly for one shader
  --search-op <keyword>  find shaders by opcode, decoration, or "cube"
  --self-test            synthetic parser/decoder checks (no cache needed)
"""

from __future__ import annotations

import argparse
import fnmatch
import gzip
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable, Optional

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CACHE = ROOT / "assets" / "shaders" / "wos_shader_cache.cpp.gz"

SMOL_MAGIC = 0x534D4F4C  # "SMOL" little-endian
SPIRV_MAGIC = 0x07230203
FIELD_COUNT = 23

# ---------------------------------------------------------------------------
# SMOL-V tables generated from third_party/smolv/smolv.cpp
# ---------------------------------------------------------------------------

# Packed opcode metadata: bit0 has_result, bit1 has_type, bit2 varrest, rest delta.
OP_DATA_PACKED: tuple = (
    0, 3, 0, 4, 0, 0, 0, 0, 4, 3, 0, 1, 7, 23, 4, 4,
    4, 4, 3, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 4, 3, 3, 3, 3, 75, 7, 3, 3,
    3, 3, 3, 75, 3, 3, 7, 3, 0, 75, 3, 7, 3, 15, 20, 0,
    0, 7, 3, 3, 3, 3, 3, 4, 4, 1, 0, 0, 3, 15, 23, 23,
    75, 15, 23, 11, 3, 3, 3, 23, 23, 31, 31, 23, 23, 31, 31, 23,
    31, 31, 23, 28, 11, 11, 11, 19, 11, 19, 11, 11, 3, 11, 11, 11,
    11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 15, 11, 3, 11, 11,
    19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19,
    19, 19, 19, 19, 19, 19, 19, 19, 19, 3, 11, 11, 11, 11, 11, 11,
    11, 19, 19, 19, 19, 19, 19, 19, 11, 27, 19, 19, 19, 19, 19, 19,
    19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19, 19,
    3, 3, 19, 19, 19, 19, 19, 19, 11, 35, 27, 27, 11, 11, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0, 3, 3,
    24, 16, 3, 3, 0, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 20, 12, 1, 8, 28, 0, 0, 0, 0, 0,
    0, 0, 3, 3, 0, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 3, 3, 3, 3, 3, 0,
    0, 3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 3, 3, 0, 0, 3,
    3, 23, 23, 31, 31, 23, 23, 31, 31, 23, 31, 31, 11, 0, 3, 0,
    3, 3, 3, 3, 3, 3, 3, 3, 7, 20, 3, 4, 4, 15, 15, 15,
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
)

# SPIR-V opcode table indexed by raw opcode number (#N for unknown).
SPIRV_OP_NAMES: tuple = (
    'Nop', 'Undef', 'SourceContinued', 'Source', 'SourceExtension', 'Name', 'MemberName', 'String', 'Line', '#9', 'Extension', 'ExtInstImport', 'ExtInst', 'VectorShuffleCompact', 'MemoryModel', 'EntryPoint',
    'ExecutionMode', 'Capability', '#18', 'TypeVoid', 'TypeBool', 'TypeInt', 'TypeFloat', 'TypeVector', 'TypeMatrix', 'TypeImage', 'TypeSampler', 'TypeSampledImage', 'TypeArray', 'TypeRuntimeArray', 'TypeStruct', 'TypeOpaque',
    'TypePointer', 'TypeFunction', 'TypeEvent', 'TypeDeviceEvent', 'TypeReserveId', 'TypeQueue', 'TypePipe', 'TypeForwardPointer', '#40', 'ConstantTrue', 'ConstantFalse', 'Constant', 'ConstantComposite', 'ConstantSampler', 'ConstantNull', '#47',
    'SpecConstantTrue', 'SpecConstantFalse', 'SpecConstant', 'SpecConstantComposite', 'SpecConstantOp', '#53', 'Function', 'FunctionParameter', 'FunctionEnd', 'FunctionCall', '#58', 'Variable', 'ImageTexelPointer', 'Load', 'Store', 'CopyMemory',
    'CopyMemorySized', 'AccessChain', 'InBoundsAccessChain', 'PtrAccessChain', 'ArrayLength', 'GenericPtrMemSemantics', 'InBoundsPtrAccessChain', 'Decorate', 'MemberDecorate', 'DecorationGroup', 'GroupDecorate', 'GroupMemberDecorate', '#76', 'VectorExtractDynamic', 'VectorInsertDynamic', 'VectorShuffle',
    'CompositeConstruct', 'CompositeExtract', 'CompositeInsert', 'CopyObject', 'Transpose', '#85', 'SampledImage', 'ImageSampleImplicitLod', 'ImageSampleExplicitLod', 'ImageSampleDrefImplicitLod', 'ImageSampleDrefExplicitLod', 'ImageSampleProjImplicitLod', 'ImageSampleProjExplicitLod', 'ImageSampleProjDrefImplicitLod', 'ImageSampleProjDrefExplicitLod', 'ImageFetch',
    'ImageGather', 'ImageDrefGather', 'ImageRead', 'ImageWrite', 'Image', 'ImageQueryFormat', 'ImageQueryOrder', 'ImageQuerySizeLod', 'ImageQuerySize', 'ImageQueryLod', 'ImageQueryLevels', 'ImageQuerySamples', '#108', 'ConvertFToU', 'ConvertFToS', 'ConvertSToF',
    'ConvertUToF', 'UConvert', 'SConvert', 'FConvert', 'QuantizeToF16', 'ConvertPtrToU', 'SatConvertSToU', 'SatConvertUToS', 'ConvertUToPtr', 'PtrCastToGeneric', 'GenericCastToPtr', 'GenericCastToPtrExplicit', 'Bitcast', '#125', 'SNegate', 'FNegate',
    'IAdd', 'FAdd', 'ISub', 'FSub', 'IMul', 'FMul', 'UDiv', 'SDiv', 'FDiv', 'UMod', 'SRem', 'SMod', 'FRem', 'FMod', 'VectorTimesScalar', 'MatrixTimesScalar',
    'VectorTimesMatrix', 'MatrixTimesVector', 'MatrixTimesMatrix', 'OuterProduct', 'Dot', 'IAddCarry', 'ISubBorrow', 'UMulExtended', 'SMulExtended', '#153', 'Any', 'All', 'IsNan', 'IsInf', 'IsFinite', 'IsNormal',
    'SignBitSet', 'LessOrGreater', 'Ordered', 'Unordered', 'LogicalEqual', 'LogicalNotEqual', 'LogicalOr', 'LogicalAnd', 'LogicalNot', 'Select', 'IEqual', 'INotEqual', 'UGreaterThan', 'SGreaterThan', 'UGreaterThanEqual', 'SGreaterThanEqual',
    'ULessThan', 'SLessThan', 'ULessThanEqual', 'SLessThanEqual', 'FOrdEqual', 'FUnordEqual', 'FOrdNotEqual', 'FUnordNotEqual', 'FOrdLessThan', 'FUnordLessThan', 'FOrdGreaterThan', 'FUnordGreaterThan', 'FOrdLessThanEqual', 'FUnordLessThanEqual', 'FOrdGreaterThanEqual', 'FUnordGreaterThanEqual',
    '#192', '#193', 'ShiftRightLogical', 'ShiftRightArithmetic', 'ShiftLeftLogical', 'BitwiseOr', 'BitwiseXor', 'BitwiseAnd', 'Not', 'BitFieldInsert', 'BitFieldSExtract', 'BitFieldUExtract', 'BitReverse', 'BitCount', '#206', 'DPdx',
    'DPdy', 'Fwidth', 'DPdxFine', 'DPdyFine', 'FwidthFine', 'DPdxCoarse', 'DPdyCoarse', 'FwidthCoarse', '#216', '#217', 'EmitVertex', 'EndPrimitive', 'EmitStreamVertex', 'EndStreamPrimitive', '#222', '#223',
    'ControlBarrier', 'MemoryBarrier', '#226', 'AtomicLoad', 'AtomicStore', 'AtomicExchange', 'AtomicCompareExchange', 'AtomicCompareExchangeWeak', 'AtomicIIncrement', 'AtomicIDecrement', 'AtomicIAdd', 'AtomicISub', 'AtomicSMin', 'AtomicUMin', 'AtomicSMax', 'AtomicUMax',
    'AtomicAnd', 'AtomicOr', 'AtomicXor', '#243', '#244', 'Phi', 'LoopMerge', 'SelectionMerge', 'Label', 'Branch', 'BranchConditional', 'Switch', 'Kill', 'Return', 'ReturnValue', 'Unreachable',
    'LifetimeStart', 'LifetimeStop', '#258', 'GroupAsyncCopy', 'GroupWaitEvents', 'GroupAll', 'GroupAny', 'GroupBroadcast', 'GroupIAdd', 'GroupFAdd', 'GroupFMin', 'GroupUMin', 'GroupSMin', 'GroupFMax', 'GroupUMax', 'GroupSMax',
    '#272', '#273', 'ReadPipe', 'WritePipe', 'ReservedReadPipe', 'ReservedWritePipe', 'ReserveReadPipePackets', 'ReserveWritePipePackets', 'CommitReadPipe', 'CommitWritePipe', 'IsValidReserveId', 'GetNumPipePackets', 'GetMaxPipePackets', 'GroupReserveReadPipePackets', 'GroupReserveWritePipePackets', 'GroupCommitReadPipe',
    'GroupCommitWritePipe', '#289', '#290', 'EnqueueMarker', 'EnqueueKernel', 'GetKernelNDrangeSubGroupCount', 'GetKernelNDrangeMaxSubGroupSize', 'GetKernelWorkGroupSize', 'GetKernelPreferredWorkGroupSizeMultiple', 'RetainEvent', 'ReleaseEvent', 'CreateUserEvent', 'IsValidEvent', 'SetUserEventStatus', 'CaptureEventProfilingInfo', 'GetDefaultQueue',
    'BuildNDRange', 'ImageSparseSampleImplicitLod', 'ImageSparseSampleExplicitLod', 'ImageSparseSampleDrefImplicitLod', 'ImageSparseSampleDrefExplicitLod', 'ImageSparseSampleProjImplicitLod', 'ImageSparseSampleProjExplicitLod', 'ImageSparseSampleProjDrefImplicitLod', 'ImageSparseSampleProjDrefExplicitLod', 'ImageSparseFetch', 'ImageSparseGather', 'ImageSparseDrefGather', 'ImageSparseTexelsResident', 'NoLine', 'AtomicFlagTestAndSet', 'AtomicFlagClear',
    'ImageSparseRead', 'SizeOf', 'TypePipeStorage', 'ConstantPipeStorage', 'CreatePipeFromPipeStorage', 'GetKernelLocalSizeForSubgroupCount', 'GetKernelMaxNumSubgroups', 'TypeNamedBarrier', 'NamedBarrierInitialize', 'MemoryNamedBarrier', 'ModuleProcessed', 'ExecutionModeId', 'DecorateId', 'GroupNonUniformElect', 'GroupNonUniformAll', 'GroupNonUniformAny',
    'GroupNonUniformAllEqual', 'GroupNonUniformBroadcast', 'GroupNonUniformBroadcastFirst', 'GroupNonUniformBallot', 'GroupNonUniformInverseBallot', 'GroupNonUniformBallotBitExtract', 'GroupNonUniformBallotBitCount', 'GroupNonUniformBallotFindLSB', 'GroupNonUniformBallotFindMSB', 'GroupNonUniformShuffle', 'GroupNonUniformShuffleXor', 'GroupNonUniformShuffleUp', 'GroupNonUniformShuffleDown', 'GroupNonUniformIAdd', 'GroupNonUniformFAdd', 'GroupNonUniformIMul',
    'GroupNonUniformFMul', 'GroupNonUniformSMin', 'GroupNonUniformUMin', 'GroupNonUniformFMin', 'GroupNonUniformSMax', 'GroupNonUniformUMax', 'GroupNonUniformFMax', 'GroupNonUniformBitwiseAnd', 'GroupNonUniformBitwiseOr', 'GroupNonUniformBitwiseXor', 'GroupNonUniformLogicalAnd', 'GroupNonUniformLogicalOr', 'GroupNonUniformLogicalXor', 'GroupNonUniformQuadBroadcast', 'GroupNonUniformQuadSwap',
)

# SMOL-V swaps common opcodes into the < 16 range (smolv_RemapOp).
REMAP_OPS = {
    0: 71, 71: 0,
    1: 61, 61: 1,
    2: 62, 62: 2,
    3: 65, 65: 3,
    4: 79, 79: 4,
    7: 72, 72: 7,
    8: 248, 248: 8,
    9: 59, 59: 9,
    10: 133, 133: 10,
    11: 129, 129: 11,
    14: 32, 32: 14,
    15: 127, 127: 15,
}

# ---------------------------------------------------------------------------
# SPIR-V enum display tables
# ---------------------------------------------------------------------------

DECORATION_NAMES = {
    0: "RelaxedPrecision",
    1: "SpecId",
    2: "Block",
    3: "BufferBlock",
    4: "RowMajor",
    5: "ColMajor",
    6: "ArrayStride",
    7: "MatrixStride",
    8: "GLSLShared",
    9: "GLSLPacked",
    10: "CPacked",
    11: "BuiltIn",
    13: "NoPerspective",
    14: "Flat",
    15: "Patch",
    16: "Centroid",
    17: "Sample",
    18: "Invariant",
    19: "Restrict",
    20: "Aliased",
    21: "Volatile",
    22: "Constant",
    23: "Coherent",
    24: "NonWritable",
    25: "NonReadable",
    26: "Uniform",
    27: "UniformId",
    28: "SaturatedConversion",
    29: "Stream",
    30: "Location",
    31: "Component",
    32: "Index",
    33: "Binding",
    34: "DescriptorSet",
    35: "Offset",
    36: "XfbBuffer",
    37: "XfbStride",
    38: "FuncParamAttr",
    39: "FPRoundingMode",
    40: "FPFastMathMode",
    41: "LinkageAttributes",
    42: "NoContraction",
    43: "InputAttachmentIndex",
    44: "Alignment",
    45: "MaxByteOffset",
    46: "AlignmentId",
    47: "MaxByteOffsetId",
    4469: "NoSignedWrap",
    4470: "NoUnsignedWrap",
    5300: "NonUniform",
}

BUILTIN_NAMES = {
    0: "Position",
    1: "PointSize",
    3: "ClipDistance",
    4: "CullDistance",
    5: "VertexId",
    6: "InstanceId",
    7: "PrimitiveId",
    8: "InvocationId",
    9: "Layer",
    10: "ViewportIndex",
    11: "TessLevelOuter",
    12: "TessLevelInner",
    13: "TessCoord",
    14: "PatchVertices",
    15: "FragCoord",
    16: "PointCoord",
    17: "FrontFacing",
    18: "SampleId",
    19: "SamplePosition",
    20: "SampleMask",
    22: "FragDepth",
    23: "HelperInvocation",
    24: "NumWorkgroups",
    25: "WorkgroupSize",
    26: "WorkgroupId",
    27: "LocalInvocationId",
    28: "GlobalInvocationId",
    29: "LocalInvocationIndex",
    30: "WorkDim",
    31: "GlobalSize",
    32: "EnqueuedWorkgroupSize",
    33: "GlobalOffset",
    34: "GlobalLinearId",
    36: "SubgroupSize",
    37: "SubgroupMaxSize",
    38: "NumSubgroups",
    39: "NumEnqueuedSubgroups",
    40: "SubgroupId",
    41: "SubgroupLocalInvocationId",
    42: "VertexIndex",
    43: "InstanceIndex",
    5014: "FragStencilRefEXT",
}

EXEC_MODEL_NAMES = {
    0: "Vertex",
    1: "TessellationControl",
    2: "TessellationEvaluation",
    3: "Geometry",
    4: "Fragment",
    5: "GLCompute",
    6: "Kernel",
}

STORAGE_CLASS_NAMES = {
    0: "UniformConstant",
    1: "Input",
    2: "Uniform",
    3: "Output",
    4: "Workgroup",
    5: "CrossWorkgroup",
    6: "Private",
    7: "Function",
    8: "Generic",
    9: "PushConstant",
    10: "AtomicCounter",
    11: "Image",
    12: "StorageBuffer",
    5349: "PhysicalStorageBuffer",
}

DIM_NAMES = {
    0: "1D",
    1: "2D",
    2: "3D",
    3: "Cube",
    4: "Rect",
    5: "Buffer",
    6: "SubpassData",
}

IMAGE_FORMAT_NAMES = {
    0: "Unknown",
    1: "Rgba32f",
    2: "Rgba16f",
    3: "R32f",
    4: "Rgba8",
    5: "Rgba8Snorm",
    6: "Rg32f",
    7: "Rg16f",
    8: "R11fG11fB10f",
    9: "R16f",
    10: "Rgba16",
    11: "Rgb10A2",
    12: "Rg16",
    13: "Rg8",
    14: "R16",
    15: "R8",
    16: "Rgba16Snorm",
    17: "Rg16Snorm",
    18: "Rg8Snorm",
    19: "R16Snorm",
    20: "R8Snorm",
    21: "Rgba32i",
    22: "Rgba16i",
    23: "Rgba8i",
    24: "R32i",
    25: "Rg32i",
    26: "Rg16i",
    27: "Rg8i",
    28: "R16i",
    29: "R8i",
    30: "Rgba32ui",
    31: "Rgba16ui",
    32: "Rgba8ui",
    33: "R32ui",
    34: "Rgb10a2ui",
    35: "Rg32ui",
    36: "Rg16ui",
    37: "Rg8ui",
    38: "R16ui",
    39: "R8ui",
}

# (offset field, size field) in ShaderCacheEntry for each module family.
@dataclass(frozen=True)
class VariantDef:
    key: str
    label: str
    offset_field: int
    size_field: int


VARIANTS = (
    VariantDef("trimmed", "trimmed (base)", 3, 4),
    VariantDef("full", "full", 13, 14),
    VariantDef("pos", "pos (position-only)", 17, 18),
    VariantDef("vel", "vel (velocity)", 21, 22),
)

VARIANT_ALIASES = {
    "trimmed": "trimmed",
    "base": "trimmed",
    "default": "trimmed",
    "trim": "trimmed",
    "full": "full",
    "pos": "pos",
    "position": "pos",
    "positiononly": "pos",
    "position-only": "pos",
    "position_only": "pos",
    "vel": "vel",
    "velocity": "vel",
    "all": "all",
}


def op_table_name(op: int) -> str:
    """Raw table name (without Op prefix; '#N' for unknown opcodes)."""
    if 0 <= op < len(SPIRV_OP_NAMES):
        return SPIRV_OP_NAMES[op]
    return f"#{op}"


def op_display_name(op: int) -> str:
    name = op_table_name(op)
    if name.startswith("#"):
        return name
    return "Op" + name


def decoration_name(dec: int) -> str:
    return DECORATION_NAMES.get(dec, f"Decoration#{dec}")


def builtin_name(builtin: int) -> str:
    return BUILTIN_NAMES.get(builtin, f"BuiltIn#{builtin}")


def exec_model_name(model: Optional[int]) -> str:
    if model is None:
        return "Unknown"
    return EXEC_MODEL_NAMES.get(model, f"ExecutionModel#{model}")


# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------


def read_varint(data: bytes, pos: int) -> tuple[int, int]:
    n = len(data)
    if pos >= n:
        raise ValueError("truncated SMOL-V varint")
    b = data[pos]
    pos += 1
    if b < 0x80:
        return b, pos
    val = b & 0x7F
    shift = 7
    while True:
        if pos >= n:
            raise ValueError("truncated SMOL-V varint")
        b = data[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if b < 0x80:
            return val, pos
        shift += 7
        if shift > 49:
            raise ValueError("SMOL-V varint too long")


def zigzag_decode(u: int) -> int:
    return (u >> 1) ^ -(u & 1)


def decode_string_words(words: Iterable[int]) -> str:
    raw = b"".join(struct.pack("<I", w & 0xFFFFFFFF) for w in words)
    end = raw.find(b"\x00")
    if end != -1:
        raw = raw[:end]
    return raw.decode("utf-8", "replace")


# ---------------------------------------------------------------------------
# SMOL-V decoder (pure Python port of third_party/smolv/smolv.cpp)
# ---------------------------------------------------------------------------


def decode_smolv(data: bytes) -> list[int]:
    """Decode one SMOL-V module to SPIR-V words, validating exact output size."""
    if len(data) < 24:
        raise ValueError("truncated SMOL-V header")
    magic, word1, generator, bound, schema, decoded_size = struct.unpack_from(
        "<6I", data, 0
    )
    if magic != SMOL_MAGIC:
        raise ValueError("bad SMOL-V magic")
    smol_version = word1 >> 24
    if smol_version > 1:
        raise ValueError(f"unsupported SMOL-V version {smol_version}")
    known_ops = 367 if smol_version >= 1 else 331

    out: list[int] = [
        SPIRV_MAGIC,
        word1 & 0x00FFFFFF,
        generator,
        bound,
        schema,
    ]
    pos = 24
    n = len(data)
    prev_result = 0
    prev_decorate = 0

    def opdata(op: int) -> tuple[int, int, int, int]:
        if 0 <= op < known_ops and op < len(OP_DATA_PACKED):
            p = OP_DATA_PACKED[op]
            return p & 1, (p >> 1) & 1, p >> 3, (p >> 2) & 1
        return 0, 0, 0, 0

    while pos < n:
        val, pos = read_varint(data, pos)
        instr_len = ((val >> 20) << 4) | ((val >> 4) & 0xF)
        op = ((val >> 4) & 0xFFF0) | (val & 0xF)
        op = REMAP_OPS.get(op, op)
        instr_len += 1
        if op in (79, 13):  # VectorShuffle / VectorShuffleCompact
            instr_len += 4
        if op == 71:  # Decorate
            instr_len += 2
        if op in (61, 65):  # Load / AccessChain
            instr_len += 3
        was_swizzle = op == 13
        if was_swizzle:
            op = 79

        has_res, has_type, delta, varrest = opdata(op)
        out.append((instr_len << 16) | op)
        ioffs = 1

        if has_type:
            v, pos = read_varint(data, pos)
            out.append(v)
            ioffs += 1
        if has_res:
            v, pos = read_varint(data, pos)
            v = (prev_result + zigzag_decode(v)) & 0xFFFFFFFF
            out.append(v)
            prev_result = v
            ioffs += 1

        if op in (71, 72):  # Decorate / MemberDecorate target delta
            v, pos = read_varint(data, pos)
            v = (prev_decorate + zigzag_decode(v)) & 0xFFFFFFFF
            out.append(v)
            prev_decorate = v
            ioffs += 1

        if op == 72:  # MemberDecorate run-length bundle
            if pos >= n:
                raise ValueError("truncated MemberDecorate bundle")
            count = data[pos]
            pos += 1
            prev_index = 0
            prev_offset = 0
            for member in range(count):
                v, pos = read_varint(data, pos)
                member_index = (v + prev_index) & 0xFFFFFFFF
                prev_index = member_index

                member_dec, pos = read_varint(data, pos)
                if member_dec == 0 or 2 <= member_dec <= 5:
                    member_len = 4
                elif 29 <= member_dec <= 37:
                    member_len = 5
                else:
                    raw_len, pos = read_varint(data, pos)
                    member_len = raw_len + 4

                if member != 0:
                    out.append((member_len << 16) | op)
                    out.append(prev_decorate)
                out.append(member_index)
                out.append(member_dec)
                if member_dec == 35:  # Offset: delta coded
                    if member_len != 5:
                        raise ValueError("bad MemberDecorate Offset length")
                    v, pos = read_varint(data, pos)
                    v = (v + prev_offset) & 0xFFFFFFFF
                    out.append(v)
                    prev_offset = v
                    ioffs += 1
                else:
                    for _ in range(4, member_len):
                        v, pos = read_varint(data, pos)
                        out.append(v)
                        ioffs += 1
            continue

        for _ in range(delta):
            if ioffs >= instr_len:
                break
            v, pos = read_varint(data, pos)
            out.append((prev_result - zigzag_decode(v)) & 0xFFFFFFFF)
            ioffs += 1

        if was_swizzle and instr_len <= 9:
            if pos >= n:
                raise ValueError("truncated VectorShuffleCompact byte")
            swizzle = data[pos]
            pos += 1
            if instr_len > 5:
                out.append((swizzle >> 6) & 3)
            if instr_len > 6:
                out.append((swizzle >> 4) & 3)
            if instr_len > 7:
                out.append((swizzle >> 2) & 3)
            if instr_len > 8:
                out.append(swizzle & 3)
        elif varrest:
            while ioffs < instr_len:
                v, pos = read_varint(data, pos)
                out.append(v)
                ioffs += 1
        else:
            while ioffs < instr_len:
                if pos + 4 > n:
                    raise ValueError("truncated SMOL-V raw word")
                out.append(struct.unpack_from("<I", data, pos)[0])
                pos += 4
                ioffs += 1

    if pos != n:
        raise ValueError(f"SMOL-V trailing bytes: {pos} != {n}")
    if len(out) * 4 != decoded_size:
        raise ValueError(
            f"SMOL-V decoded size mismatch: {len(out) * 4} != {decoded_size}"
        )
    return out


# ---------------------------------------------------------------------------
# Fast scanner for summaries/searches (does not materialize decoded words)
# ---------------------------------------------------------------------------


@dataclass
class ScanResult:
    stage: Optional[int] = None
    relaxed: int = 0
    op_counts: dict[int, int] = field(default_factory=dict)
    decoration_counts: dict[int, int] = field(default_factory=dict)
    dim_counts: dict[int, int] = field(default_factory=dict)


def scan_smolv(
    data: bytes,
    track_ops: frozenset[int] = frozenset(),
    track_decorations: frozenset[int] = frozenset(),
    track_dim: bool = False,
) -> ScanResult:
    """Scan a SMOL-V module's opcodes/decorations without building SPIR-V words.

    Validates stream position and decoded-size consistency, matching
    decode_smolv's operand skipping exactly.
    """
    if len(data) < 24:
        raise ValueError("truncated SMOL-V header")
    magic, word1, _gen, _bound, _schema, decoded_size = struct.unpack_from(
        "<6I", data, 0
    )
    if magic != SMOL_MAGIC:
        raise ValueError("bad SMOL-V magic")
    smol_version = word1 >> 24
    if smol_version > 1:
        raise ValueError(f"unsupported SMOL-V version {smol_version}")
    known_ops = 367 if smol_version >= 1 else 331

    d = data
    n = len(d)
    p = 24
    stage: Optional[int] = None
    relaxed = 0
    op_counts: dict[int, int] = {}
    dec_counts: dict[int, int] = {}
    dim_counts: dict[int, int] = {}
    body_words = 0

    while p < n:
        # read length+opcode varint (inline for speed)
        b = d[p]
        p += 1
        if b < 0x80:
            val = b
        else:
            val = b & 0x7F
            shift = 7
            while True:
                if p >= n:
                    raise ValueError("truncated SMOL-V varint")
                b = d[p]
                p += 1
                val |= (b & 0x7F) << shift
                if b < 0x80:
                    break
                shift += 7
                if shift > 49:
                    raise ValueError("SMOL-V varint too long")

        instr_len = ((val >> 20) << 4) | ((val >> 4) & 0xF)
        op = ((val >> 4) & 0xFFF0) | (val & 0xF)
        op = REMAP_OPS.get(op, op)
        instr_len += 1
        if op in (79, 13):
            instr_len += 4
        if op == 71:
            instr_len += 2
        if op in (61, 65):
            instr_len += 3
        was_swizzle = op == 13
        if was_swizzle:
            op = 79

        if op < known_ops and op < len(OP_DATA_PACKED):
            packed = OP_DATA_PACKED[op]
            has_res = packed & 1
            has_type = (packed >> 1) & 1
            delta = packed >> 3
            varrest = (packed >> 2) & 1
        else:
            has_res = has_type = delta = varrest = 0

        ioffs = 1
        if has_type:
            b = d[p]
            p += 1
            if b >= 0x80:
                while True:
                    if p >= n:
                        raise ValueError("truncated SMOL-V varint")
                    b = d[p]
                    p += 1
                    if b < 0x80:
                        break
            ioffs += 1
        if has_res:
            b = d[p]
            p += 1
            if b >= 0x80:
                while True:
                    if p >= n:
                        raise ValueError("truncated SMOL-V varint")
                    b = d[p]
                    p += 1
                    if b < 0x80:
                        break
            ioffs += 1
        if op == 71 or op == 72:
            b = d[p]
            p += 1
            if b >= 0x80:
                while True:
                    if p >= n:
                        raise ValueError("truncated SMOL-V varint")
                    b = d[p]
                    p += 1
                    if b < 0x80:
                        break
            ioffs += 1

        if op == 72:  # MemberDecorate bundle
            if p >= n:
                raise ValueError("truncated MemberDecorate bundle")
            count = d[p]
            p += 1
            bundle_words = instr_len
            for member in range(count):
                # member index delta (discard)
                b = d[p]
                p += 1
                if b >= 0x80:
                    while True:
                        if p >= n:
                            raise ValueError("truncated SMOL-V varint")
                        b = d[p]
                        p += 1
                        if b < 0x80:
                            break
                # decoration id
                b = d[p]
                p += 1
                if b < 0x80:
                    member_dec = b
                else:
                    member_dec = b & 0x7F
                    shift = 7
                    while True:
                        if p >= n:
                            raise ValueError("truncated SMOL-V varint")
                        b = d[p]
                        p += 1
                        member_dec |= (b & 0x7F) << shift
                        if b < 0x80:
                            break
                        shift += 7
                        if shift > 49:
                            raise ValueError("SMOL-V varint too long")
                if member_dec == 0 or 2 <= member_dec <= 5:
                    member_len = 4
                elif 29 <= member_dec <= 37:
                    member_len = 5
                else:
                    b = d[p]
                    p += 1
                    if b < 0x80:
                        raw_len = b
                    else:
                        raw_len = b & 0x7F
                        shift = 7
                        while True:
                            if p >= n:
                                raise ValueError("truncated SMOL-V varint")
                            b = d[p]
                            p += 1
                            raw_len |= (b & 0x7F) << shift
                            if b < 0x80:
                                break
                            shift += 7
                            if shift > 49:
                                raise ValueError("SMOL-V varint too long")
                    member_len = raw_len + 4
                if member != 0:
                    bundle_words += member_len
                if member_dec == 0:
                    relaxed += 1
                if member_dec in track_decorations:
                    dec_counts[member_dec] = dec_counts.get(member_dec, 0) + 1
                if member_dec == 35:
                    # offset delta
                    b = d[p]
                    p += 1
                    if b >= 0x80:
                        while True:
                            if p >= n:
                                raise ValueError("truncated SMOL-V varint")
                            b = d[p]
                            p += 1
                            if b < 0x80:
                                break
                else:
                    for _ in range(4, member_len):
                        b = d[p]
                        p += 1
                        if b >= 0x80:
                            while True:
                                if p >= n:
                                    raise ValueError("truncated SMOL-V varint")
                                b = d[p]
                                p += 1
                                if b < 0x80:
                                    break
            body_words += bundle_words
            if op in track_ops:
                op_counts[op] = op_counts.get(op, 0) + count
            continue

        # relative operands
        for _ in range(delta):
            if ioffs >= instr_len:
                break
            b = d[p]
            p += 1
            if b >= 0x80:
                while True:
                    if p >= n:
                        raise ValueError("truncated SMOL-V varint")
                    b = d[p]
                    p += 1
                    if b < 0x80:
                        break
            ioffs += 1

        if was_swizzle and instr_len <= 9:
            if p >= n:
                raise ValueError("truncated VectorShuffleCompact byte")
            p += 1
        elif varrest:
            if op == 15:  # EntryPoint: first varint is execution model
                if ioffs < instr_len:
                    b = d[p]
                    p += 1
                    if b < 0x80:
                        stage_val = b
                    else:
                        stage_val = b & 0x7F
                        shift = 7
                        while True:
                            if p >= n:
                                raise ValueError("truncated SMOL-V varint")
                            b = d[p]
                            p += 1
                            stage_val |= (b & 0x7F) << shift
                            if b < 0x80:
                                break
                            shift += 7
                            if shift > 49:
                                raise ValueError("SMOL-V varint too long")
                    if stage is None:
                        stage = stage_val
                    ioffs += 1
            elif op == 25:  # TypeImage: sampled type, then dim
                if ioffs < instr_len:
                    # sampled type (skip)
                    b = d[p]
                    p += 1
                    if b >= 0x80:
                        while True:
                            if p >= n:
                                raise ValueError("truncated SMOL-V varint")
                            b = d[p]
                            p += 1
                            if b < 0x80:
                                break
                    ioffs += 1
                if track_dim and ioffs < instr_len:
                    b = d[p]
                    p += 1
                    if b < 0x80:
                        dim = b
                    else:
                        dim = b & 0x7F
                        shift = 7
                        while True:
                            if p >= n:
                                raise ValueError("truncated SMOL-V varint")
                            b = d[p]
                            p += 1
                            dim |= (b & 0x7F) << shift
                            if b < 0x80:
                                break
                            shift += 7
                            if shift > 49:
                                raise ValueError("SMOL-V varint too long")
                    dim_counts[dim] = dim_counts.get(dim, 0) + 1
                    ioffs += 1
            elif op == 71:  # Decorate: first varint is decoration id
                if ioffs < instr_len:
                    b = d[p]
                    p += 1
                    if b < 0x80:
                        dec = b
                    else:
                        dec = b & 0x7F
                        shift = 7
                        while True:
                            if p >= n:
                                raise ValueError("truncated SMOL-V varint")
                            b = d[p]
                            p += 1
                            dec |= (b & 0x7F) << shift
                            if b < 0x80:
                                break
                            shift += 7
                            if shift > 49:
                                raise ValueError("SMOL-V varint too long")
                    if dec == 0:
                        relaxed += 1
                    if dec in track_decorations:
                        dec_counts[dec] = dec_counts.get(dec, 0) + 1
                    ioffs += 1
            # skip remaining varint operands
            while ioffs < instr_len:
                b = d[p]
                p += 1
                if b >= 0x80:
                    while True:
                        if p >= n:
                            raise ValueError("truncated SMOL-V varint")
                        b = d[p]
                        p += 1
                        if b < 0x80:
                            break
                ioffs += 1
        else:
            raw_bytes = 4 * (instr_len - ioffs)
            if p + raw_bytes > n:
                raise ValueError("truncated SMOL-V raw words")
            p += raw_bytes

        body_words += instr_len
        if op in track_ops:
            op_counts[op] = op_counts.get(op, 0) + 1

    if p != n:
        raise ValueError(f"SMOL-V trailing bytes: {p} != {n}")
    if (5 + body_words) * 4 != decoded_size:
        raise ValueError(
            f"SMOL-V scanned size mismatch: {(5 + body_words) * 4} != {decoded_size}"
        )
    return ScanResult(stage, relaxed, op_counts, dec_counts, dim_counts)


# ---------------------------------------------------------------------------
# Cache source parsing / loading
# ---------------------------------------------------------------------------

ENTRY_RE = re.compile(
    r"ShaderCacheEntry\s+g_shaderCacheEntries\[\]\s*=\s*\{(.*?)\n\};", re.S
)
LAYOUT_RE = re.compile(r"g_shaderVertexLayouts\[\]\s*=\s*\{(.*?)\};", re.S)
BLOB_RE = re.compile(
    r"const\s+uint8_t\s+g_compressedSpirvCache\[\]\s*=\s*\{(.*?)\};", re.S
)


@dataclass
class CacheData:
    path: Path
    entries: list[list[int]]
    layouts: list[int]
    blob: bytes
    compressed_size: int
    declared_compressed_size: Optional[int]
    declared_decompressed_size: Optional[int]
    declared_entry_count: Optional[int]


def parse_size_const(src: str, name: str) -> Optional[int]:
    m = re.search(rf"const\s+size_t\s+{name}\s*=\s*(\d+)\s*;", src)
    return int(m.group(1)) if m else None


def parse_cache_text(
    src: str,
) -> tuple[list[list[int]], list[int], bytes, dict[str, Optional[int]]]:
    m = ENTRY_RE.search(src)
    if not m:
        raise ValueError("g_shaderCacheEntries[] not found in cache source")
    entries: list[list[int]] = []
    for line_no, raw_line in enumerate(m.group(1).splitlines(), 1):
        line = raw_line.strip().rstrip(",")
        if not line:
            continue
        row = [int(tok, 0) for tok in re.findall(r"0x[0-9A-Fa-f]+|\d+", line)]
        if len(row) != FIELD_COUNT:
            raise ValueError(
                f"entry row {line_no} has {len(row)} fields, expected {FIELD_COUNT}"
            )
        entries.append(row)

    lm = LAYOUT_RE.search(src)
    layouts: list[int] = []
    if lm:
        layouts = [
            int(tok, 0)
            for tok in re.findall(r"0x[0-9A-Fa-f]+|\d+", lm.group(1))
        ]

    bm = BLOB_RE.search(src)
    if not bm:
        raise ValueError("g_compressedSpirvCache[] not found in cache source")
    body = bm.group(1).strip()
    if body:
        tokens = body.split(",")
        if tokens and not tokens[-1].strip():
            tokens.pop()
        try:
            blob = bytes(map(int, tokens))
        except ValueError as exc:
            raise ValueError("malformed g_compressedSpirvCache[] byte array") from exc
    else:
        blob = b""

    meta = {
        "compressed_size": parse_size_const(src, "g_spirvCacheCompressedSize"),
        "decompressed_size": parse_size_const(src, "g_spirvCacheDecompressedSize"),
        "entry_count": parse_size_const(src, "g_shaderCacheEntryCount"),
    }
    return entries, layouts, blob, meta


def decompress_zstd(data: bytes) -> bytes:
    try:
        from compression import zstd  # Python 3.14+ stdlib

        return zstd.decompress(data)
    except ImportError:
        pass
    tool = shutil.which("zstd")
    if not tool:
        raise RuntimeError(
            "Zstandard decompression requires Python 3.14+ (compression.zstd) "
            "or the zstd CLI on PATH"
        )
    proc = subprocess.run([tool, "-d", "-c"], input=data, capture_output=True)
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", "replace").strip()
        raise RuntimeError(f"zstd decompression failed: {err}")
    return proc.stdout


def validate_cache_data(cache: CacheData) -> None:
    entries = cache.entries
    if cache.declared_entry_count is not None and len(entries) != cache.declared_entry_count:
        raise ValueError(
            f"entry count mismatch: parsed {len(entries)}, declared "
            f"{cache.declared_entry_count}"
        )
    if (
        cache.declared_decompressed_size is not None
        and len(cache.blob) != cache.declared_decompressed_size
    ):
        raise ValueError(
            f"decompressed size mismatch: got {len(cache.blob)}, declared "
            f"{cache.declared_decompressed_size}"
        )
    if (
        cache.declared_compressed_size is not None
        and cache.compressed_size != cache.declared_compressed_size
    ):
        raise ValueError(
            f"compressed size mismatch: parsed {cache.compressed_size}, declared "
            f"{cache.declared_compressed_size}"
        )

    blob_len = len(cache.blob)
    spans: dict[tuple[int, int], None] = {}
    for row in entries:
        if row[7] > 0:
            end = row[6] + row[7] * 2
            if row[6] < 0 or end > len(cache.layouts):
                raise ValueError(
                    f"vertex layout range out of bounds for hash {row[0]:016x}"
                )
        for variant in VARIANTS:
            off = row[variant.offset_field]
            size = row[variant.size_field]
            if size == 0:
                continue
            if off < 0 or off + size > blob_len:
                raise ValueError(
                    f"span out of bounds for hash {row[0]:016x} {variant.key}: "
                    f"offset {off} size {size}"
                )
            spans[(off, size)] = None
            magic = struct.unpack_from("<I", cache.blob, off)[0]
            if magic != SMOL_MAGIC:
                raise ValueError(
                    f"bad SMOL-V magic for hash {row[0]:016x} {variant.key} "
                    f"at offset {off}"
                )
    ordered = sorted(spans)
    prev_end = -1
    for off, size in ordered:
        if off < prev_end:
            raise ValueError(f"overlapping cache spans at offset {off}")
        prev_end = off + size


def load_cache(path: Path) -> CacheData:
    if not path.exists():
        raise FileNotFoundError(f"shader cache not found: {path}")
    with gzip.open(path, "rt", encoding="utf-8") as f:
        src = f.read()
    entries, layouts, compressed, meta = parse_cache_text(src)
    blob = decompress_zstd(compressed)
    cache = CacheData(
        path=path,
        entries=entries,
        layouts=layouts,
        blob=blob,
        compressed_size=len(compressed),
        declared_compressed_size=meta["compressed_size"],
        declared_decompressed_size=meta["decompressed_size"],
        declared_entry_count=meta["entry_count"],
    )
    validate_cache_data(cache)
    return cache


# ---------------------------------------------------------------------------
# SPIR-V module analysis
# ---------------------------------------------------------------------------


@dataclass
class ModuleAnalysis:
    version: int
    generator: int
    bound: int
    schema: int
    stage: Optional[int]
    entry_point_id: Optional[int]
    entry_point_name: Optional[str]
    types: dict[int, tuple[str, tuple[int, ...]]] = field(default_factory=dict)
    variables: dict[int, tuple[int, int, Optional[int]]] = field(default_factory=dict)
    names: dict[int, str] = field(default_factory=dict)
    decorations: dict[int, list[tuple[int, tuple[int, ...]]]] = field(
        default_factory=dict
    )
    member_decorations: dict[int, list[tuple[int, int, tuple[int, ...]]]] = (
        field(default_factory=dict)
    )
    spec_constants: dict[int, tuple[str, int, tuple[int, ...]]] = field(
        default_factory=dict
    )
    constants: dict[int, tuple[str, int, tuple[int, ...]]] = field(
        default_factory=dict
    )
    other_constants: dict[int, tuple[str, int, tuple[int, ...]]] = field(
        default_factory=dict
    )
    op_counts: dict[int, int] = field(default_factory=dict)

    @property
    def relaxed_ids(self) -> list[int]:
        ids: list[int] = []
        for target, ds in self.decorations.items():
            for dec, _extra in ds:
                if dec == 0:
                    ids.append(target)
                    break
        return ids


CONSTANT_OP_NAMES = {
    "Constant",
    "ConstantTrue",
    "ConstantFalse",
    "ConstantNull",
    "ConstantComposite",
    "ConstantSampler",
    "SpecConstant",
    "SpecConstantTrue",
    "SpecConstantFalse",
    "SpecConstantOp",
    "SpecConstantComposite",
}


def analyze_words(words: list[int]) -> ModuleAnalysis:
    if len(words) < 5 or words[0] != SPIRV_MAGIC:
        raise ValueError("not a SPIR-V module")
    a = ModuleAnalysis(
        version=words[1],
        generator=words[2],
        bound=words[3],
        schema=words[4],
        stage=None,
        entry_point_id=None,
        entry_point_name=None,
    )
    i = 5
    n = len(words)
    while i < n:
        header = words[i]
        instr_len = header >> 16
        op = header & 0xFFFF
        if instr_len < 1 or i + instr_len > n:
            raise ValueError(f"malformed SPIR-V instruction at word {i}")
        args = words[i + 1 : i + instr_len]
        a.op_counts[op] = a.op_counts.get(op, 0) + 1
        base = op_table_name(op)

        if op == 15 and len(args) >= 3:  # OpEntryPoint
            if a.stage is None:
                a.stage = args[0]
                a.entry_point_id = args[1]
                a.entry_point_name = decode_string_words(args[2:])
        elif op == 5 and len(args) >= 2:  # OpName
            a.names[args[0]] = decode_string_words(args[1:])
        elif op == 71 and len(args) >= 2:  # OpDecorate
            target = args[0]
            dec = args[1]
            a.decorations.setdefault(target, []).append((dec, tuple(args[2:])))
        elif op == 72 and len(args) >= 3:  # OpMemberDecorate
            a.member_decorations.setdefault(args[0], []).append(
                (args[1], args[2], tuple(args[3:]))
            )
        elif base.startswith("Type") and base != "TypeForwardPointer" and args:
            a.types[args[0]] = (base, tuple(args[1:]))
        elif op == 59 and len(args) >= 3:  # OpVariable
            a.variables[args[1]] = (
                args[0],
                args[2],
                args[3] if len(args) > 3 else None,
            )
        elif base in CONSTANT_OP_NAMES and len(args) >= 2:
            rid = args[1]
            entry = (base, args[0], tuple(args[2:]))
            if base.startswith("Spec"):
                a.spec_constants[rid] = entry
            elif base in ("Constant", "ConstantTrue", "ConstantFalse", "ConstantNull"):
                a.constants[rid] = entry
            else:
                a.other_constants[rid] = entry
        i += instr_len
    return a


def decoration_values(
    analysis: ModuleAnalysis, target: int, dec_id: int
) -> list[tuple[int, ...]]:
    return [
        extra
        for dec, extra in analysis.decorations.get(target, ())
        if dec == dec_id
    ]


def has_decoration(analysis: ModuleAnalysis, target: int, dec_id: int) -> bool:
    return any(dec == dec_id for dec, _extra in analysis.decorations.get(target, ()))


def decoration_first(
    analysis: ModuleAnalysis, target: int, dec_id: int
) -> Optional[int]:
    for extra in decoration_values(analysis, target, dec_id):
        if extra:
            return extra[0]
    return None


def pointer_pointee(
    analysis: ModuleAnalysis, type_id: int
) -> tuple[Optional[int], int]:
    t = analysis.types.get(type_id)
    if t and t[0] == "TypePointer" and len(t[1]) >= 2:
        return t[1][0], t[1][1]
    return None, type_id


def format_literal_value(
    analysis: ModuleAnalysis, type_id: int, words: tuple[int, ...]
) -> str:
    t = analysis.types.get(type_id)
    if not t:
        if not words:
            return "0"
        return " ".join(str(w) for w in words)
    name, ops = t
    if name == "TypeInt" and ops:
        width = ops[0]
        signed = bool(ops[1]) if len(ops) > 1 else False
        if width <= 32:
            raw = (words[0] if words else 0) & 0xFFFFFFFF
            if width < 32:
                raw &= (1 << width) - 1
                if signed and (raw & (1 << (width - 1))):
                    raw -= 1 << width
            elif signed and (raw & 0x80000000):
                raw -= 1 << 32
            return str(raw)
        raw = (words[0] if words else 0) | (
            (words[1] << 32) if len(words) > 1 else 0
        )
        if width < 64:
            raw &= (1 << width) - 1
            if signed and (raw & (1 << (width - 1))):
                raw -= 1 << width
        elif signed and (raw & (1 << 63)):
            raw -= 1 << 64
        return str(raw)
    if name == "TypeFloat" and ops and words:
        width = ops[0]
        if width == 32:
            val = struct.unpack("<f", struct.pack("<I", words[0] & 0xFFFFFFFF))[0]
            return repr(val)
        if width == 64 and len(words) > 1:
            bits = (words[0] & 0xFFFFFFFF) | ((words[1] & 0xFFFFFFFF) << 32)
            val = struct.unpack("<d", struct.pack("<Q", bits))[0]
            return repr(val)
    if not words:
        return "0"
    return " ".join(str(w) for w in words)


def constant_value_str(analysis: ModuleAnalysis, cid: int) -> str:
    info = analysis.spec_constants.get(cid) or analysis.constants.get(cid)
    if not info:
        return f"%{cid}"
    kind, type_id, ops = info
    if kind in ("ConstantTrue", "SpecConstantTrue"):
        return "true"
    if kind in ("ConstantFalse", "SpecConstantFalse"):
        return "false"
    if kind == "ConstantNull":
        return "null"
    if kind in ("Constant", "SpecConstant"):
        return format_literal_value(analysis, type_id, ops)
    return f"%{cid}"


def format_type(analysis: ModuleAnalysis, tid: int, depth: int = 0) -> str:
    if depth > 24:
        return f"%{tid}"
    t = analysis.types.get(tid)
    if not t:
        return f"%{tid}"
    name, ops = t
    if name == "TypeVoid":
        return "void"
    if name == "TypeBool":
        return "bool"
    if name == "TypeInt":
        width = ops[0] if ops else 0
        signed = ops[1] if len(ops) > 1 else 0
        return ("i" if signed else "u") + str(width)
    if name == "TypeFloat":
        return "f" + str(ops[0] if ops else "?")
    if name == "TypeVector" and len(ops) >= 2:
        return f"{format_type(analysis, ops[0], depth + 1)}x{ops[1]}"
    if name == "TypeMatrix" and len(ops) >= 2:
        col = format_type(analysis, ops[0], depth + 1)
        return f"matrix({col}, cols={ops[1]})"
    if name == "TypeImage" and len(ops) >= 7:
        sampled_type, dim, depth_op, arrayed, ms, sampled, fmt = ops[:7]
        dim_s = DIM_NAMES.get(dim, f"Dim#{dim}")
        fmt_s = IMAGE_FORMAT_NAMES.get(fmt, f"Format#{fmt}")
        return (
            f"image({dim_s}, {format_type(analysis, sampled_type, depth + 1)}, "
            f"depth={depth_op}, arrayed={arrayed}, ms={ms}, sampled={sampled}, "
            f"format={fmt_s}({fmt}))"
        )
    if name == "TypeSampler":
        return "sampler"
    if name == "TypeSampledImage" and ops:
        return f"sampled_image({format_type(analysis, ops[0], depth + 1)})"
    if name == "TypeArray" and len(ops) >= 2:
        length = constant_value_str(analysis, ops[1])
        return f"{format_type(analysis, ops[0], depth + 1)}[{length}]"
    if name == "TypeRuntimeArray" and ops:
        return f"{format_type(analysis, ops[0], depth + 1)}[]"
    if name == "TypeStruct":
        if not ops:
            return "struct {}"
        inner = ", ".join(format_type(analysis, x, depth + 1) for x in ops)
        return f"struct {{ {inner} }}"
    if name == "TypePointer" and len(ops) >= 2:
        storage = STORAGE_CLASS_NAMES.get(ops[0], f"StorageClass#{ops[0]}")
        return f"ptr[{storage}]({format_type(analysis, ops[1], depth + 1)})"
    if name == "TypeFunction" and ops:
        ret = format_type(analysis, ops[0], depth + 1)
        params = ", ".join(format_type(analysis, x, depth + 1) for x in ops[1:])
        return f"fn({params}) -> {ret}"
    if name == "TypeOpaque":
        try:
            return f'opaque("{decode_string_words(ops)}")'
        except Exception:
            pass
    if name in ("TypeEvent", "TypeDeviceEvent", "TypeReserveId", "TypeQueue", "TypePipe"):
        return name[4:]
    if ops:
        inner = ", ".join(str(x) for x in ops)
        return f"{name}({inner})"
    return name


def type_size(analysis: ModuleAnalysis, tid: int, depth: int = 0) -> Optional[int]:
    if depth > 24:
        return None
    t = analysis.types.get(tid)
    if not t:
        return None
    name, ops = t
    if name in ("TypeInt", "TypeFloat") and ops:
        width = ops[0]
        return width // 8 if width % 8 == 0 else None
    if name == "TypeBool":
        return None
    if name == "TypeVector" and len(ops) >= 2:
        comp = type_size(analysis, ops[0], depth + 1)
        return comp * ops[1] if comp is not None else None
    if name == "TypeMatrix" and len(ops) >= 2:
        col = type_size(analysis, ops[0], depth + 1)
        return col * ops[1] if col is not None else None
    if name == "TypeArray" and len(ops) >= 2:
        elem = type_size(analysis, ops[0], depth + 1)
        info = analysis.constants.get(ops[1]) or analysis.spec_constants.get(ops[1])
        if elem is None or not info or info[0] not in ("Constant", "SpecConstant"):
            return None
        try:
            count = int(constant_value_str(analysis, ops[1]))
        except ValueError:
            return None
        return elem * count
    if name == "TypeStruct":
        if not ops:
            return 0
        member_offsets = {}
        for member, dec, extra in analysis.member_decorations.get(tid, ()):
            if dec == 35 and extra:
                member_offsets[member] = extra[0]
        end = 0
        known = False
        for idx, member_type in enumerate(ops):
            size = type_size(analysis, member_type, depth + 1)
            if idx in member_offsets:
                known = True
                if size is not None:
                    end = max(end, member_offsets[idx] + size)
        return end if known else None
    return None


def format_var_label(analysis: ModuleAnalysis, vid: int) -> str:
    name = analysis.names.get(vid)
    if name:
        return f'%{vid} "{name}"'
    return f"%{vid}"


def variable_pointee_info(
    analysis: ModuleAnalysis, vid: int
) -> tuple[Optional[int], int, Optional[int], int]:
    var_type, storage, _init = analysis.variables[vid]
    pointer_storage, pointee = pointer_pointee(analysis, var_type)
    return pointer_storage, pointee, var_type, storage


def describe_interface_var(analysis: ModuleAnalysis, vid: int) -> str:
    _ptr_storage, pointee, _var_type, _storage = variable_pointee_info(analysis, vid)
    parts = [f"type={format_type(analysis, pointee)}"]
    loc = decoration_first(analysis, vid, 30)
    if loc is not None:
        parts.append(f"location={loc}")
    builtin = decoration_first(analysis, vid, 11)
    if builtin is not None:
        parts.append(f"builtin={builtin_name(builtin)}")
    component = decoration_first(analysis, vid, 31)
    if component is not None:
        parts.append(f"component={component}")
    index = decoration_first(analysis, vid, 32)
    if index is not None:
        parts.append(f"index={index}")
    if has_decoration(analysis, vid, 0):
        parts.append("RelaxedPrecision")
    for dec in (13, 14, 15, 16, 17, 18):
        if has_decoration(analysis, vid, dec):
            parts.append(decoration_name(dec))
    return f"{format_var_label(analysis, vid)}  " + "  ".join(parts)


def describe_binding_var(analysis: ModuleAnalysis, vid: int) -> str:
    _ptr_storage, pointee, _var_type, storage = variable_pointee_info(analysis, vid)
    set_val = decoration_first(analysis, vid, 34)
    binding = decoration_first(analysis, vid, 33)
    set_s = str(set_val) if set_val is not None else "?"
    bind_s = str(binding) if binding is not None else "?"
    storage_name = STORAGE_CLASS_NAMES.get(storage, f"StorageClass#{storage}")
    relaxed = "  RelaxedPrecision" if has_decoration(analysis, vid, 0) else ""
    return (
        f"set={set_s} binding={bind_s}  {format_var_label(analysis, vid)}  "
        f"{storage_name}  {format_type(analysis, pointee)}{relaxed}"
    )


def struct_member_layout(
    analysis: ModuleAnalysis, struct_id: int
) -> list[tuple[int, int, Optional[int], Optional[int], str]]:
    """Return (member, type_id, offset, size, type_str) for each struct member."""
    t = analysis.types.get(struct_id)
    if not t or t[0] != "TypeStruct":
        return []
    ops = t[1]
    offsets: dict[int, int] = {}
    for member, dec, extra in analysis.member_decorations.get(struct_id, ()):
        if dec == 35 and extra:
            offsets[member] = extra[0]
    result = []
    for idx, member_type in enumerate(ops):
        off = offsets.get(idx)
        size = type_size(analysis, member_type)
        result.append(
            (idx, member_type, off, size, format_type(analysis, member_type))
        )
    return result


def describe_block(
    analysis: ModuleAnalysis,
    vid: int,
    prefix: str,
    include_binding: bool,
) -> str:
    _ptr_storage, pointee, _var_type, _storage = variable_pointee_info(analysis, vid)
    t = analysis.types.get(pointee)
    pieces: list[str] = []
    if include_binding:
        set_val = decoration_first(analysis, vid, 34)
        binding = decoration_first(analysis, vid, 33)
        pieces.append(
            f"set={set_val if set_val is not None else '?'} "
            f"binding={binding if binding is not None else '?'}"
        )
    if t and t[0] == "TypeStruct":
        members = struct_member_layout(analysis, pointee)
        offsets = [m[2] for m in members if m[2] is not None]
        sizes = [
            (m[2], m[3]) for m in members if m[2] is not None and m[3] is not None
        ]
        if offsets:
            start = min(offsets)
            end = max(off + size for off, size in sizes) if sizes else max(offsets)
            range_s = f"[{start},{end})"
        else:
            range_s = "unknown"
        member_parts = []
        for idx, _tid, off, _size, type_s in members:
            off_s = f"@{off}" if off is not None else f"#{idx}"
            member_parts.append(f"{off_s}: {type_s}")
        pieces.append(
            f"{prefix} {format_var_label(analysis, vid)}: bytes {range_s}, "
            f"struct %{pointee} {{ " + ", ".join(member_parts) + " }"
        )
    else:
        pieces.append(
            f"{prefix} {format_var_label(analysis, vid)}: "
            f"{format_type(analysis, pointee)}"
        )
    return "  ".join(pieces)


def describe_spec_constants(analysis: ModuleAnalysis) -> list[str]:
    spec_ids: list[tuple[int, int]] = []
    for target, ds in analysis.decorations.items():
        for dec, extra in ds:
            if dec == 1 and extra:
                spec_ids.append((extra[0], target))
    spec_ids.sort()
    lines: list[str] = []
    targets_with_specid: set[int] = set()
    for spec_id, target in spec_ids:
        targets_with_specid.add(target)
        info = analysis.spec_constants.get(target)
        if not info:
            lines.append(
                f"SpecId {spec_id} -> {format_var_label(analysis, target)} "
                "(no matching OpSpecConstant definition)"
            )
            continue
        kind, tid, ops = info
        type_s = format_type(analysis, tid)
        if kind == "SpecConstant":
            value = format_literal_value(analysis, tid, ops)
            lines.append(
                f"SpecId {spec_id} -> {format_var_label(analysis, target)} "
                f"OpSpecConstant type={type_s} default={value}"
            )
        elif kind == "SpecConstantTrue":
            lines.append(
                f"SpecId {spec_id} -> {format_var_label(analysis, target)} "
                f"OpSpecConstantTrue type={type_s} default=true"
            )
        elif kind == "SpecConstantFalse":
            lines.append(
                f"SpecId {spec_id} -> {format_var_label(analysis, target)} "
                f"OpSpecConstantFalse type={type_s} default=false"
            )
        elif kind == "SpecConstantOp":
            opc = ops[0] if ops else None
            operands = " ".join(f"%{x}" for x in ops[1:])
            opc_s = op_display_name(opc) if opc is not None else "?"
            lines.append(
                f"SpecId {spec_id} -> {format_var_label(analysis, target)} "
                f"OpSpecConstantOp {opc_s} type={type_s} operands=[{operands}]"
            )
        else:
            lines.append(
                f"SpecId {spec_id} -> {format_var_label(analysis, target)} "
                f"{kind} type={type_s}"
            )
    derived = [
        (rid, info)
        for rid, info in analysis.spec_constants.items()
        if info[0] == "SpecConstantOp" and rid not in targets_with_specid
    ]
    if derived:
        derived.sort()
        parts = []
        for rid, info in derived:
            ops = info[2]
            opc_s = op_display_name(ops[0]) if ops else "?"
            parts.append(f"%{rid}={opc_s}")
        if len(parts) > 16:
            parts = parts[:16] + [f"... (+{len(parts) - 16} more)"]
        lines.append("derived OpSpecConstantOp: " + ", ".join(parts))
    return lines


def image_op_counts(analysis: ModuleAnalysis) -> list[tuple[str, int]]:
    counts: dict[str, int] = {}
    for opcode, count in analysis.op_counts.items():
        name = op_table_name(opcode)
        if name.startswith("Image"):
            disp = op_display_name(opcode)
            counts[disp] = counts.get(disp, 0) + count
    return sorted(counts.items())


def decorations_summary(analysis: ModuleAnalysis) -> str:
    counts: Counter[int] = Counter()
    for ds in analysis.decorations.values():
        for dec, _extra in ds:
            counts[dec] += 1
    if not counts:
        return "(none)"
    parts = []
    for dec in sorted(counts):
        parts.append(f"{decoration_name(dec)}={counts[dec]}")
    return ", ".join(parts)


def format_header_version(version: int) -> str:
    return f"{version >> 16}.{(version >> 8) & 0xFF}"


def print_variant_metadata(
    entry: list[int],
    variant: VariantDef,
    offset: int,
    compressed_size: int,
    words: list[int],
    analysis: ModuleAnalysis,
) -> None:
    decoded_size = len(words) * 4
    print(f"Variant: {variant.label}")
    print(f"  Offset: {offset}")
    print(
        f"  Size: {compressed_size} compressed bytes, {decoded_size} decoded bytes "
        f"({len(words)} words)"
    )
    print(f"  Stage: {exec_model_name(analysis.stage)} (execution model {analysis.stage})")
    ep = "?"
    if analysis.entry_point_id is not None:
        ep = f"%{analysis.entry_point_id}"
        if analysis.entry_point_name is not None:
            ep += f' "{analysis.entry_point_name}"'
    print(f"  Entry point: {ep}")
    print(
        f"  SPIR-V: {format_header_version(analysis.version)}, "
        f"generator=0x{analysis.generator:08x}, bound={analysis.bound}, "
        f"schema={analysis.schema}"
    )

    inputs: list[int] = []
    outputs: list[int] = []
    bindings: list[int] = []
    push_blocks: list[int] = []
    uniform_blocks: list[int] = []
    for vid in analysis.variables:
        _var_type, storage, _init = analysis.variables[vid]
        if storage == 1:
            inputs.append(vid)
        elif storage == 3:
            outputs.append(vid)
        elif storage == 0:
            bindings.append(vid)
        elif storage == 9:
            push_blocks.append(vid)
        elif storage in (2, 12):
            uniform_blocks.append(vid)

    print(f"  Inputs ({len(inputs)}):")
    if inputs:
        for vid in inputs:
            print(f"    {describe_interface_var(analysis, vid)}")
    else:
        print("    (none)")
    print(f"  Outputs ({len(outputs)}):")
    if outputs:
        for vid in outputs:
            print(f"    {describe_interface_var(analysis, vid)}")
    else:
        print("    (none)")

    print(f"  Texture bindings ({len(bindings)}):")
    if bindings:
        for vid in bindings:
            print(f"    {describe_binding_var(analysis, vid)}")
    else:
        print("    (none)")

    print("  Constant ranges:")
    if push_blocks:
        for vid in push_blocks:
            print(f"    {describe_block(analysis, vid, 'PushConstant', False)}")
    else:
        print("    PushConstant: (none)")
    if uniform_blocks:
        for vid in uniform_blocks:
            print(f"    {describe_block(analysis, vid, 'UniformBlock', True)}")
    spec_lines = describe_spec_constants(analysis)
    if spec_lines:
        for line in spec_lines:
            print(f"    {line}")
    else:
        print("    SpecConstants: (none)")

    relaxed_ids = analysis.relaxed_ids
    if relaxed_ids:
        if len(relaxed_ids) <= 64:
            id_list = " ".join(f"%{x}" for x in relaxed_ids)
            print(
                f"  Relaxed precision: yes ({len(relaxed_ids)} "
                f"RelaxedPrecision IDs: {id_list})"
            )
        else:
            first_ids = " ".join(f"%{x}" for x in relaxed_ids[:32])
            print(
                f"  Relaxed precision: yes ({len(relaxed_ids)} "
                f"RelaxedPrecision IDs; first 32: {first_ids} ...)"
            )
    else:
        print("  Relaxed precision: no (0 RelaxedPrecision IDs)")

    img_ops = image_op_counts(analysis)
    if img_ops:
        print("  Image ops: " + ", ".join(f"{n}={c}" for n, c in img_ops))
    else:
        print("  Image ops: (none)")
    print(f"  Decorations: {decorations_summary(analysis)}")


# ---------------------------------------------------------------------------
# Built-in fallback disassembly
# ---------------------------------------------------------------------------


def instruction_result_id(op: int, args: list[int], known_ops: int = 367) -> Optional[int]:
    if op >= known_ops or op >= len(OP_DATA_PACKED):
        return None
    packed = OP_DATA_PACKED[op]
    if not (packed & 1):  # has_result
        return None
    idx = 1 if ((packed >> 1) & 1) else 0  # has_type occupies operand 0
    return args[idx] if idx < len(args) else None


def format_decoration_operands(dec: int, extra: Iterable[int]) -> str:
    extras = list(extra)
    name = decoration_name(dec)
    if dec == 11 and extras:  # BuiltIn
        return f"BuiltIn {builtin_name(extras[0])}"
    if not extras:
        return name
    return " ".join([name] + [str(x) for x in extras])


def builtin_disasm(words: list[int]) -> str:
    """Pure-Python fallback showing Decorations, TypeImage, image samples, relaxed ops."""
    lines: list[str] = []
    relaxed_ids: set[int] = set()
    i = 5
    while i < len(words):
        header = words[i]
        instr_len = header >> 16
        op = header & 0xFFFF
        if instr_len < 1 or i + instr_len > len(words):
            break
        args = words[i + 1 : i + instr_len]
        if op == 71 and len(args) >= 2 and args[1] == 0:  # Decorate RelaxedPrecision
            relaxed_ids.add(args[0])
        i += instr_len

    lines.append(f"; RelaxedPrecision IDs ({len(relaxed_ids)}): "
                 + (" ".join(f"%{x}" for x in sorted(relaxed_ids)) or "(none)"))
    i = 5
    while i < len(words):
        header = words[i]
        instr_len = header >> 16
        op = header & 0xFFFF
        if instr_len < 1 or i + instr_len > len(words):
            break
        args = words[i + 1 : i + instr_len]
        base = op_table_name(op)
        shown = False

        if op == 15 and len(args) >= 3:  # EntryPoint
            name = decode_string_words(args[2:])
            print_line = (
                f'OpEntryPoint {exec_model_name(args[0])} %{args[1]} "{name}"'
            )
            lines.append(print_line)
            shown = True
        elif op == 71 and len(args) >= 2:  # Decorate
            extras = args[2:]
            lines.append(
                f"OpDecorate %{args[0]} {format_decoration_operands(args[1], extras)}"
            )
            shown = True
        elif op == 72 and len(args) >= 3:  # MemberDecorate
            extras = args[3:]
            lines.append(
                f"OpMemberDecorate %{args[0]} {args[1]} "
                f"{format_decoration_operands(args[2], extras)}"
            )
            shown = True
        elif op == 25 and len(args) >= 8:  # TypeImage
            rid = args[0]
            sampled_type, dim = args[1], args[2]
            depth_op, arrayed, ms, sampled, fmt = args[3:8]
            fmt_s = IMAGE_FORMAT_NAMES.get(fmt, f"Format#{fmt}")
            dim_s = DIM_NAMES.get(dim, f"Dim#{dim}")
            lines.append(
                f"%{rid} = OpTypeImage %{sampled_type} {dim_s} {depth_op} "
                f"{arrayed} {ms} {sampled} {fmt_s}({fmt})"
            )
            shown = True
        elif base.startswith("ImageSample"):
            packed = OP_DATA_PACKED[op] if op < len(OP_DATA_PACKED) else 0
            has_type = (packed >> 1) & 1
            has_res = packed & 1
            rid = instruction_result_id(op, args)
            start = has_type + has_res
            body = " ".join(f"%{x}" for x in args[start:])
            pre = f"%{rid} = " if rid is not None else ""
            line = f"{pre}{op_display_name(op)} {body}".rstrip()
            if rid is not None and rid in relaxed_ids:
                line += " ; RelaxedPrecision"
            lines.append(line)
            shown = True
        elif base == "SampledImage":
            packed = OP_DATA_PACKED[op] if op < len(OP_DATA_PACKED) else 0
            has_type = (packed >> 1) & 1
            has_res = packed & 1
            rid = instruction_result_id(op, args)
            start = has_type + has_res
            body = " ".join(f"%{x}" for x in args[start:])
            pre = f"%{rid} = " if rid is not None else ""
            line = f"{pre}OpSampledImage {body}".rstrip()
            if rid is not None and rid in relaxed_ids:
                line += " ; RelaxedPrecision"
            lines.append(line)
            shown = True

        if not shown:
            rid = instruction_result_id(op, args)
            if rid is not None and rid in relaxed_ids:
                packed = OP_DATA_PACKED[op] if op < len(OP_DATA_PACKED) else 0
                has_type = (packed >> 1) & 1
                has_res = packed & 1
                start = has_type + has_res
                body = " ".join(f"%{x}" for x in args[start:])
                lines.append(
                    f"%{rid} = {op_display_name(op)} {body} ; RelaxedPrecision".rstrip()
                )
        i += instr_len
    return "\n".join(lines) + "\n"


def disassemble_words(words: list[int]) -> tuple[str, str]:
    """Return (text, tool_description). Falls back to builtins if spirv-dis fails."""
    tool = shutil.which("spirv-dis")
    if tool:
        fd, tmp_path = tempfile.mkstemp(prefix="wos_shader_", suffix=".spv")
        try:
            payload = struct.pack(f"<{len(words)}I", *words)
            with os.fdopen(fd, "wb") as f:
                f.write(payload)
            proc = subprocess.run(
                [tool, tmp_path], capture_output=True, text=True
            )
            if proc.returncode == 0 and proc.stdout:
                return proc.stdout, f"spirv-dis ({tool})"
            reason = (proc.stderr or "spirv-dis failed").strip().splitlines()
            note = reason[0] if reason else "spirv-dis failed"
            return (
                builtin_disasm(words),
                f"built-in scanner (spirv-dis failed: {note})",
            )
        except OSError as exc:
            return builtin_disasm(words), f"built-in scanner (spirv-dis error: {exc})"
        finally:
            try:
                os.unlink(tmp_path)
            except OSError:
                pass
    return builtin_disasm(words), "built-in scanner (spirv-dis not found on PATH)"


# ---------------------------------------------------------------------------
# Search keyword resolution
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class SearchSpec:
    keyword: str
    label: str
    ops: frozenset[int] = frozenset()
    decorations: frozenset[int] = frozenset()
    dims: frozenset[int] = frozenset()

    @property
    def track_dim(self) -> bool:
        return bool(self.dims)


DIM_ALIASES = {
    "1d": 0,
    "2d": 1,
    "3d": 2,
    "cube": 3,
    "cubemap": 3,
    "cubeimage": 3,
    "cubesampling": 3,
    "rect": 4,
    "buffer": 5,
    "subpass": 6,
    "subpassdata": 6,
}

def normalize_keyword(text: str) -> str:
    s = text.strip().lower()
    s = s.replace("_", "").replace("-", "").replace(" ", "")
    if s.startswith("op"):
        s = s[2:]
    return s


_SEARCH_OP_MAP: Optional[dict[str, list[int]]] = None
_SEARCH_DEC_MAP: Optional[dict[str, list[int]]] = None


def search_maps() -> tuple[dict[str, list[int]], dict[str, list[int]]]:
    global _SEARCH_OP_MAP, _SEARCH_DEC_MAP
    if _SEARCH_OP_MAP is None or _SEARCH_DEC_MAP is None:
        op_map: dict[str, list[int]] = {}
        for code, name in enumerate(SPIRV_OP_NAMES):
            if name.startswith("#"):
                continue
            key = normalize_keyword(name)
            op_map.setdefault(key, []).append(code)
        dec_map: dict[str, list[int]] = {}
        for dec_id, name in DECORATION_NAMES.items():
            key = normalize_keyword(name)
            dec_map.setdefault(key, []).append(dec_id)
        _SEARCH_OP_MAP = op_map
        _SEARCH_DEC_MAP = dec_map
    return _SEARCH_OP_MAP, _SEARCH_DEC_MAP


def resolve_search_keyword(keyword: str) -> SearchSpec:
    if not keyword or not keyword.strip():
        raise ValueError("empty search keyword")
    raw_norm = normalize_keyword(keyword)
    op_map, dec_map = search_maps()

    if raw_norm in DIM_ALIASES:
        dim = DIM_ALIASES[raw_norm]
        return SearchSpec(
            keyword=keyword,
            label=f"OpTypeImage Dim={DIM_NAMES.get(dim, dim)}",
            dims=frozenset({dim}),
        )

    # Exact opcode (with or without Op prefix / underscores) takes precedence.
    if raw_norm in op_map:
        codes = frozenset(op_map[raw_norm])
        names = ", ".join(op_display_name(c) for c in sorted(codes))
        return SearchSpec(keyword=keyword, label=f"opcode {names}", ops=codes)

    if raw_norm in dec_map:
        ids = frozenset(dec_map[raw_norm])
        names = ", ".join(decoration_name(i) for i in sorted(ids))
        return SearchSpec(
            keyword=keyword, label=f"decoration {names}", decorations=ids
        )

    if raw_norm in ("relaxed", "fp16", "fp16relaxed"):
        return SearchSpec(
            keyword=keyword,
            label="decoration RelaxedPrecision",
            decorations=frozenset({0}),
        )

    # Wildcards (* / ?) over normalized opcode/decoration names.
    if "*" in raw_norm or "?" in raw_norm:
        ops: set[int] = set()
        decs: set[int] = set()
        for key, codes in op_map.items():
            if fnmatch.fnmatchcase(key, raw_norm):
                ops.update(codes)
        for key, ids in dec_map.items():
            if fnmatch.fnmatchcase(key, raw_norm):
                decs.update(ids)
        if ops or decs:
            parts = []
            if ops:
                parts.append(
                    "opcodes " + ", ".join(op_display_name(c) for c in sorted(ops)[:8])
                    + ("..." if len(ops) > 8 else "")
                )
            if decs:
                parts.append(
                    "decorations "
                    + ", ".join(decoration_name(i) for i in sorted(decs)[:8])
                    + ("..." if len(decs) > 8 else "")
                )
            return SearchSpec(
                keyword=keyword,
                label="; ".join(parts),
                ops=frozenset(ops),
                decorations=frozenset(decs),
            )

    # Substring fallback (e.g. "ImageSample" finds all ImageSample* opcodes).
    if raw_norm:
        ops = set()
        decs = set()
        dims = set()
        for key, codes in op_map.items():
            if raw_norm in key:
                ops.update(codes)
        for key, ids in dec_map.items():
            if raw_norm in key:
                decs.update(ids)
        for dim_id, dim_name in DIM_NAMES.items():
            if raw_norm in dim_name.lower().replace("_", ""):
                dims.add(dim_id)
        if ops or decs or dims:
            parts = []
            if ops:
                sample = ", ".join(op_display_name(c) for c in sorted(ops)[:8])
                parts.append(
                    "opcodes " + sample + ("..." if len(ops) > 8 else "")
                )
            if decs:
                sample = ", ".join(decoration_name(i) for i in sorted(decs)[:8])
                parts.append(
                    "decorations " + sample + ("..." if len(decs) > 8 else "")
                )
            if dims:
                sample = ", ".join(DIM_NAMES.get(d, str(d)) for d in sorted(dims))
                parts.append(f"OpTypeImage Dim={sample}")
            return SearchSpec(
                keyword=keyword,
                label="; ".join(parts),
                ops=frozenset(ops),
                decorations=frozenset(decs),
                dims=frozenset(dims),
            )

    examples = (
        "cube, ImageSampleExplicitLod, RelaxedPrecision, OpDecorate, "
        "OpTypeImage, OpImageSampleImplicitLod"
    )
    raise ValueError(f"unknown search keyword {keyword!r}; examples: {examples}")


# ---------------------------------------------------------------------------
# Commands
# ---------------------------------------------------------------------------


def parse_hash_arg(text: str) -> int:
    s = text.strip().lower()
    if s.startswith("0x"):
        s = s[2:]
    if not re.fullmatch(r"[0-9a-f]{1,16}", s):
        raise ValueError(f"invalid 64-bit shader hash: {text!r}")
    return int(s, 16)


def find_entry(cache: CacheData, shader_hash: int) -> list[int]:
    for row in cache.entries:
        if row[0] == shader_hash:
            return row
    raise KeyError(f"shader hash {shader_hash:016x} not found in cache")


def describe_vertex_layouts(cache: CacheData, row: list[int]) -> list[str]:
    offset, count = row[6], row[7]
    lines = [f"  Vertex layout: offset={offset}, count={count}"]
    for i in range(count):
        w0 = cache.layouts[offset + i * 2]
        w1 = cache.layouts[offset + i * 2 + 1]
        usage = w0 & 0xF
        usage_index = (w0 >> 4) & 0xF
        lines.append(
            f"    [{i}] word0=0x{w0:08x} (usage={usage}, usageIndex={usage_index}), "
            f"word1=0x{w1:08x}"
        )
    return lines


def cmd_list(cache: CacheData) -> int:
    span_cache: dict[tuple[int, int], tuple[ScanResult, int]] = {}

    def get_span(off: int, size: int) -> tuple[ScanResult, int]:
        key = (off, size)
        item = span_cache.get(key)
        if item is None:
            data = cache.blob[off : off + size]
            result = scan_smolv(data)
            decoded = struct.unpack_from("<I", data, 20)[0]
            item = (result, decoded)
            span_cache[key] = item
        return item

    entry_stage_counts: Counter[str] = Counter()
    module_stage_counts: Counter[str] = Counter()
    variant_stats = {
        v.key: {"modules": 0, "compressed": 0, "decoded": 0}
        for v in VARIANTS
    }
    relaxed_entries = 0
    relaxed_spans: set[tuple[int, int]] = set()
    relaxed_ids = 0
    unique_spans: dict[tuple[int, int], int] = {}

    for row in cache.entries:
        entry_stage: Optional[int] = None
        entry_has_relaxed = False
        for variant in VARIANTS:
            size = row[variant.size_field]
            if not size:
                continue
            off = row[variant.offset_field]
            key = (off, size)
            result, decoded = get_span(off, size)
            unique_spans[key] = decoded
            stats = variant_stats[variant.key]
            stats["modules"] += 1
            stats["compressed"] += size
            stats["decoded"] += decoded
            if entry_stage is None:
                entry_stage = result.stage
            stage_key = (
                "VS" if result.stage == 0 else "PS" if result.stage == 4
                else exec_model_name(result.stage)
            )
            module_stage_counts[stage_key] += 1
            if result.relaxed:
                entry_has_relaxed = True
                if key not in relaxed_spans:
                    relaxed_spans.add(key)
                    relaxed_ids += result.relaxed
        entry_stage_key = (
            "VS" if entry_stage == 0 else "PS" if entry_stage == 4
            else exec_model_name(entry_stage)
        )
        entry_stage_counts[entry_stage_key] += 1
        if entry_has_relaxed:
            relaxed_entries += 1

    total_modules = sum(s["modules"] for s in variant_stats.values())
    total_vs_entries = entry_stage_counts.get("VS", 0)
    total_ps_entries = entry_stage_counts.get("PS", 0)
    total_vs_modules = module_stage_counts.get("VS", 0)
    total_ps_modules = module_stage_counts.get("PS", 0)
    total_compressed_modules = sum(s["compressed"] for s in variant_stats.values())
    total_decoded_modules = sum(s["decoded"] for s in variant_stats.values())

    print(f"Shader cache: {cache.path}")
    print(f"  Blob: {cache.compressed_size} bytes compressed -> {len(cache.blob)} bytes decompressed")
    print(
        f"  Entries: {len(cache.entries)} total "
        f"(VS {total_vs_entries}, PS {total_ps_entries})"
    )
    print(
        f"  Referenced modules: {total_modules} total "
        f"(VS {total_vs_modules}, PS {total_ps_modules}); "
        f"{len(unique_spans)} unique spans, {total_compressed_modules} SMOL-V bytes -> "
        f"{total_decoded_modules} SPIR-V bytes"
    )
    print("  Module variants:")
    for variant in VARIANTS:
        stats = variant_stats[variant.key]
        print(
            f"    {variant.label}: {stats['modules']} modules, "
            f"{stats['compressed']} compressed bytes, "
            f"{stats['decoded']} decoded bytes"
        )
    print(
        f"  FP16-relaxed (RelaxedPrecision): {len(relaxed_spans)} unique modules "
        f"across {relaxed_entries} entries, {relaxed_ids} decorated IDs"
    )
    return 0


def cmd_hash(cache: CacheData, hash_text: str, variant_text: str) -> int:
    shader_hash = parse_hash_arg(hash_text)
    variant_arg = variant_text.strip().lower()
    if variant_arg not in VARIANT_ALIASES:
        raise ValueError(
            f"unknown variant {variant_text!r}; choose trimmed/base, full, pos, vel, or all"
        )
    chosen_key = VARIANT_ALIASES[variant_arg]
    row = find_entry(cache, shader_hash)

    print(f"Shader {shader_hash:016x}")
    print(
        f"  Entry flags: specConstantsMask=0x{row[5]:x}, "
        f"usesFloatConstants={row[9]}, vfetchCodeOffset={row[8]}, "
        f"interpolantMask=0x{row[10]:x}"
    )
    for line in describe_vertex_layouts(cache, row):
        print(line)

    present: list[tuple[VariantDef, int, int]] = []
    for variant in VARIANTS:
        size = row[variant.size_field]
        if size:
            present.append((variant, row[variant.offset_field], size))
    print("  Present variants: " + ", ".join(v.label for v, _o, _s in present))

    decoded_cache: dict[str, tuple[list[int], ModuleAnalysis, int, int]] = {}
    for variant, offset, size in present:
        data = cache.blob[offset : offset + size]
        words = decode_smolv(data)
        analysis = analyze_words(words)
        decoded_cache[variant.key] = (words, analysis, offset, size)
        print_variant_metadata(row, variant, offset, size, words, analysis)

    if not present:
        print("No module variants present.")
        return 0

    if chosen_key == "all":
        targets = present
    else:
        matching = [p for p in present if p[0].key == chosen_key]
        if not matching:
            raise ValueError(
                f"hash {shader_hash:016x} has no {chosen_key} variant; "
                f"present: {', '.join(v.key for v, _o, _s in present)}"
            )
        targets = matching

    for variant, _offset, _size in targets:
        words, _analysis, _off, _sz = decoded_cache[variant.key]
        text, tool_desc = disassemble_words(words)
        print()
        print(f"Disassembly ({variant.label}) using {tool_desc}:")
        print(text, end="" if text.endswith("\n") else "\n")
    return 0


def cmd_search(cache: CacheData, keyword: str) -> int:
    spec = resolve_search_keyword(keyword)
    result_cache: dict[tuple[int, int], ScanResult] = {}

    def scan_span(off: int, size: int) -> tuple[int, Optional[int]]:
        key = (off, size)
        result = result_cache.get(key)
        if result is None:
            data = cache.blob[off : off + size]
            result = scan_smolv(
                data,
                track_ops=spec.ops,
                track_decorations=spec.decorations,
                track_dim=spec.track_dim,
            )
            result_cache[key] = result
        hits = 0
        for op in spec.ops:
            hits += result.op_counts.get(op, 0)
        for dec in spec.decorations:
            hits += result.decoration_counts.get(dec, 0)
        for dim in spec.dims:
            hits += result.dim_counts.get(dim, 0)
        return hits, result.stage

    match_lines: list[tuple[int, str]] = []
    variant_hits = 0
    for row in cache.entries:
        stage: Optional[int] = None
        parts: list[str] = []
        for variant in VARIANTS:
            size = row[variant.size_field]
            if not size:
                continue
            off = row[variant.offset_field]
            hits, span_stage = scan_span(off, size)
            if stage is None:
                stage = span_stage
            if hits:
                parts.append(f"{variant.key}={hits}")
                variant_hits += 1
        if parts:
            stage_label = (
                "VS (Vertex)" if stage == 0
                else "PS (Fragment)" if stage == 4
                else exec_model_name(stage)
            )
            match_lines.append(
                (row[0], f"  {row[0]:016x}  {stage_label:<14}  " + "  ".join(parts))
            )

    match_lines.sort(key=lambda item: item[0])
    print(f"Search: {spec.keyword} -> {spec.label}")
    if not match_lines:
        print("  No shader entries matched.")
        return 0
    print(
        f"  Matched {len(match_lines)} shader entries "
        f"({variant_hits} module variants)"
    )
    for _h, line in match_lines:
        print(line)
    return 0


# ---------------------------------------------------------------------------
# Self-test
# ---------------------------------------------------------------------------

# Small SMOL-V fixture encoded/decoded by third_party/smolv/smolv.cpp (C++ codec)
# and verified byte-identical by the pure-Python decoder.
SELF_TEST_SMOLV_HEX = (
    "4c4f4d5300060101000007002000000000000000"
    "4c03000091020191020ba0040001af0f0401f3d085a306e5e4b58a06e9dc010203040506a0"
    "02010710041e0010021e00100222001000210010022200100021010004001002010000020247"
    "0003002300012308012308930214a104020aa6020220b702020c04b702020c02b502022000b5"
    "02024000bb040c020000803fb2060f1100000000ce02021010103e120909391217093e1a03"
    "0d39131f033e22010d391423018903260c0100000001008903020c030000000100ab020215ab"
    "0202163e0200173e02001839192b00391a0200c6060a07000b1834010d023401170232ad060e"
    "02e80a0d02040202114b0c2f131322082f8d1e8806"
)
SELF_TEST_SPV_LEN = 844
SELF_TEST_SPV_CRC32 = 0xA35C0087


def _pack_spv_string(text: str) -> list[int]:
    raw = text.encode("utf-8") + b"\x00"
    while len(raw) % 4:
        raw += b"\x00"
    return [struct.unpack_from("<I", raw, i)[0] for i in range(0, len(raw), 4)]


def _make_synthetic_words() -> list[int]:
    def op(name: str) -> int:
        return SPIRV_OP_NAMES.index(name)

    words = [SPIRV_MAGIC, 0x00010000, 0, 64, 0]

    def emit(name: str, *args: int) -> None:
        words.append(((len(args) + 1) << 16) | op(name))
        words.extend(args)

    # EntryPoint Fragment %2 "shaderMain" %3 %8 %4 %10 %11
    emit("EntryPoint", 4, 2, *_pack_spv_string("shaderMain"), 3, 8, 4, 10, 11)
    emit("Decorate", 3, 30, 0)       # Location 0
    emit("Decorate", 8, 30, 0)       # Location 0
    emit("Decorate", 10, 34, 0)      # DescriptorSet 0 for sampled image
    emit("Decorate", 10, 33, 0)      # Binding 0 for sampled image
    emit("Decorate", 11, 34, 0)      # DescriptorSet 0 for sampler
    emit("Decorate", 11, 33, 1)      # Binding 1 for sampler
    emit("Decorate", 9, 0)           # RelaxedPrecision
    emit("Decorate", 7, 1, 0)        # SpecId 0
    emit("Decorate", 6, 2)           # Block
    emit("MemberDecorate", 6, 0, 35, 0)   # Offset 0
    emit("MemberDecorate", 6, 1, 35, 8)   # Offset 8
    emit("MemberDecorate", 6, 2, 35, 16)  # Offset 16

    emit("TypeVoid", 1)
    emit("TypeFunction", 14, 1)
    emit("TypeFloat", 15, 32)
    emit("TypeVector", 16, 15, 4)
    emit("TypeInt", 17, 32, 0)
    emit("TypeInt", 18, 64, 0)
    emit("TypeStruct", 6, 18, 18, 18)
    emit("TypePointer", 19, 9, 6)    # PushConstant -> struct
    emit("TypePointer", 20, 1, 16)   # Input -> f32x4
    emit("TypePointer", 21, 3, 16)   # Output -> f32x4
    emit("TypeImage", 22, 15, 1, 2, 0, 0, 1, 0)   # 2D
    emit("TypeImage", 23, 15, 3, 2, 0, 0, 1, 0)   # Cube
    emit("TypeSampledImage", 24, 23)
    emit("TypeSampler", 25)
    emit("TypePointer", 26, 0, 24)   # UniformConstant -> sampled cube
    emit("TypePointer", 27, 0, 25)   # UniformConstant -> sampler

    emit("Variable", 19, 4, 9)       # PushConstant var %4
    emit("Variable", 20, 3, 1)       # Input var %3
    emit("Variable", 21, 8, 3)       # Output var %8
    emit("Variable", 26, 10, 0)      # UniformConstant cube sampled image %10
    emit("Variable", 27, 11, 0)      # UniformConstant sampler %11
    emit("SpecConstant", 17, 7, 0)   # %7 = OpSpecConstant %uint 0

    emit("Function", 1, 2, 0, 14)
    emit("Label", 5)
    emit("Load", 16, 13, 3)
    emit("ImageSampleExplicitLod", 16, 9, 10, 13, 2, 7)
    emit("FAdd", 16, 12, 13, 9)
    emit("Store", 8, 12)
    emit("Return")
    emit("FunctionEnd")
    return words


def run_self_test() -> int:
    checks = 0

    # 1. SMOL-V decoder against fixture generated by the C++ codec.
    smolv = bytes.fromhex(SELF_TEST_SMOLV_HEX)
    words = decode_smolv(smolv)
    assert len(words) * 4 == SELF_TEST_SPV_LEN, "fixture decoded size mismatch"
    import zlib

    payload = struct.pack(f"<{len(words)}I", *words)
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    assert crc == SELF_TEST_SPV_CRC32, f"fixture decoded CRC mismatch: {crc:08x}"
    checks += 2

    # 2. Fast scanner on the same fixture.
    scan = scan_smolv(
        smolv,
        track_ops=frozenset({SPIRV_OP_NAMES.index("ImageSampleExplicitLod")}),
        track_decorations=frozenset({0}),
        track_dim=True,
    )
    assert scan.stage == 4, f"scanner stage {scan.stage}"
    assert scan.relaxed == 1, f"scanner relaxed count {scan.relaxed}"
    assert scan.op_counts.get(88) == 1, f"scanner explicit lod {scan.op_counts}"
    assert scan.decoration_counts.get(0) == 1, f"scanner relax deco {scan.decoration_counts}"
    assert scan.dim_counts.get(1) == 1 and scan.dim_counts.get(3) == 1, (
        f"scanner dims {scan.dim_counts}"
    )
    checks += 5

    # 3. Metadata analyzer on the fixture words.
    fixture = analyze_words(words)
    assert fixture.stage == 4 and fixture.entry_point_name == "shaderMain"
    assert len(fixture.variables) == 5
    input_ids = [
        vid for vid, (_t, sc, _i) in fixture.variables.items() if sc == 1
    ]
    output_ids = [
        vid for vid, (_t, sc, _i) in fixture.variables.items() if sc == 3
    ]
    binding_ids = [
        vid for vid, (_t, sc, _i) in fixture.variables.items() if sc == 0
    ]
    assert input_ids == [2] and output_ids == [3], "fixture interface vars"
    assert set(binding_ids) == {4, 5}, f"fixture bindings {binding_ids}"
    assert fixture.relaxed_ids == [7], f"fixture relaxed ids {fixture.relaxed_ids}"
    binding_text = " ".join(describe_binding_var(fixture, vid) for vid in binding_ids)
    assert "set=0 binding=0" in binding_text and "set=0 binding=1" in binding_text
    assert "Cube" in binding_text and "sampled_image" in binding_text
    block_text = describe_block(fixture, 6, "PushConstant", False)
    assert "bytes [0,24)" in block_text, block_text
    spec_lines = describe_spec_constants(fixture)
    assert any("SpecId 0" in line and "OpSpecConstant" in line for line in spec_lines)
    assert any("OpImageSampleExplicitLod" in name for name, _count in image_op_counts(fixture))
    fallback = builtin_disasm(words)
    assert "OpTypeImage" in fallback and "Cube" in fallback
    assert "RelaxedPrecision" in fallback and "OpDecorate" in fallback
    assert "OpImageSampleExplicitLod" in fallback
    checks += 12

    # 4. Synthetic module analyzer (including cube/sampled-image bindings).
    synth = analyze_words(_make_synthetic_words())
    assert synth.stage == 4 and synth.entry_point_name == "shaderMain"
    synth_inputs = [
        vid for vid, (_t, sc, _i) in synth.variables.items() if sc == 1
    ]
    synth_outputs = [
        vid for vid, (_t, sc, _i) in synth.variables.items() if sc == 3
    ]
    synth_bindings = [
        vid for vid, (_t, sc, _i) in synth.variables.items() if sc == 0
    ]
    synth_push = [
        vid for vid, (_t, sc, _i) in synth.variables.items() if sc == 9
    ]
    assert synth_inputs == [3] and synth_outputs == [8]
    assert set(synth_bindings) == {10, 11}
    assert synth_push == [4]
    assert synth.relaxed_ids == [9]
    assert any("bytes [0,24)" in describe_block(synth, vid, "PushConstant", False)
               for vid in synth_push)
    spec_lines = describe_spec_constants(synth)
    assert any("SpecId 0" in line and "default=0" in line for line in spec_lines)
    synth_binding_text = " ".join(describe_binding_var(synth, vid) for vid in synth_bindings)
    assert "Cube" in synth_binding_text and "sampler" in synth_binding_text
    assert image_op_counts(synth) == [("OpImageSampleExplicitLod", 1)]
    checks += 10

    # 5. Keyword resolution.
    cube = resolve_search_keyword("cube")
    assert cube.dims == frozenset({3}) and cube.track_dim
    explicit = resolve_search_keyword("ImageSampleExplicitLod")
    assert explicit.ops == frozenset({88})
    explicit_op = resolve_search_keyword("OpImageSampleExplicitLod")
    assert explicit_op.ops == frozenset({88})
    relaxed = resolve_search_keyword("RelaxedPrecision")
    assert relaxed.decorations == frozenset({0})
    decorate = resolve_search_keyword("OpDecorate")
    assert decorate.ops == frozenset({71})
    checks += 5

    # 6. Cache source parser on a synthetic source string.
    fake_source = """
ShaderCacheEntry g_shaderCacheEntries[] = {
    { 0x123456789ABCDEF0, 0, 0, 0, 12, 5, 0, 1, 64, 1, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
};
const uint32_t g_shaderVertexLayouts[] = {0x0, 0x80008, 0x5, 0x90009};
const uint8_t g_compressedSpirvCache[] = {1, 2, 3, 4};
const size_t g_spirvCacheCompressedSize = 4;
const size_t g_spirvCacheDecompressedSize = 8;
const size_t g_shaderCacheEntryCount = 1;
"""
    entries, layouts, compressed, meta = parse_cache_text(fake_source)
    assert len(entries) == 1 and entries[0][0] == 0x123456789ABCDEF0
    assert entries[0][4] == 12 and entries[0][5] == 5
    assert layouts == [0x0, 0x80008, 0x5, 0x90009]
    assert compressed == bytes([1, 2, 3, 4])
    assert meta["compressed_size"] == 4 and meta["decompressed_size"] == 8
    assert meta["entry_count"] == 1
    checks += 6

    # 7. Optional zstd roundtrip if stdlib compression.zstd is available.
    try:
        from compression import zstd  # type: ignore

        assert decompress_zstd(zstd.compress(b"wos-shader-self-test")) == b"wos-shader-self-test"
        checks += 1
    except ImportError:
        pass

    print(f"self-test: OK ({checks} checks)")
    return 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Inspect assets/shaders/wos_shader_cache.cpp.gz (pure Python stdlib; "
            "ZSTD + SMOL-V + SPIR-V metadata)."
        )
    )
    parser.add_argument(
        "--cache",
        default=str(DEFAULT_CACHE),
        help=f"path to gzipped shader cache source (default: {DEFAULT_CACHE})",
    )
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument(
        "--list",
        action="store_true",
        help="summarize entries, VS/PS variants, module sizes, and FP16-relaxed count",
    )
    group.add_argument(
        "--hash",
        metavar="HEX_HASH",
        help="print metadata and disassembly for the shader with this 64-bit hash",
    )
    group.add_argument(
        "--search-op",
        metavar="KEYWORD",
        help=(
            "find shaders using an opcode/decoration/alias "
            "(e.g. cube, ImageSampleExplicitLod, RelaxedPrecision)"
        ),
    )
    parser.add_argument(
        "--variant",
        default="trimmed",
        help=(
            "variant to disassemble for --hash: trimmed/base (default), full, "
            "pos, vel, or all"
        ),
    )
    group.add_argument(
        "--self-test",
        action="store_true",
        help="run synthetic decoder/metadata/search checks without reading the cache",
    )
    args = parser.parse_args(argv)

    if args.self_test:
        try:
            return run_self_test()
        except Exception as exc:
            print(f"self-test: FAILED: {exc}", file=sys.stderr)
            return 1

    try:
        cache = load_cache(Path(args.cache))
        if args.list:
            return cmd_list(cache)
        if args.hash:
            return cmd_hash(cache, args.hash, args.variant)
        if args.search_op:
            return cmd_search(cache, args.search_op)
    except (OSError, ValueError, KeyError, RuntimeError, struct.error) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
