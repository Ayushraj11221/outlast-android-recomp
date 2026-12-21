#!/usr/bin/env python3
"""Static x86_64 PE -> sharded C++20 lifter for OLGame.exe using pefile + Capstone."""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
from typing import Dict, List, Optional, Set, Tuple

try:
    import pefile
except ImportError:
    pefile = None  # Checked at runtime

try:
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64
    from capstone.x86 import (
        X86_OP_IMM,
        X86_OP_MEM,
        X86_OP_REG,
        X86_REG_RAX,
        X86_REG_RIP,
    )
except ImportError:
    Cs = None


REG64_MAP: Dict[str, str] = {
    "rax": "rax", "rcx": "rcx", "rdx": "rdx", "rbx": "rbx",
    "rsp": "rsp", "rbp": "rbp", "rsi": "rsi", "rdi": "rdi",
    "r8": "r8",   "r9": "r9",   "r10": "r10", "r11": "r11",
    "r12": "r12", "r13": "r13", "r14": "r14", "r15": "r15",
}

REG32_MAP: Dict[str, str] = {
    "eax": "rax", "ecx": "rcx", "edx": "rdx", "ebx": "rbx",
    "esp": "rsp", "ebp": "rbp", "esi": "rsi", "edi": "rdi",
    "r8d": "r8",  "r9d": "r9",  "r10d": "r10", "r11d": "r11",
    "r12d": "r12", "r13d": "r13", "r14d": "r14", "r15d": "r15",
}

REG16_MAP: Dict[str, str] = {
    "ax": "rax", "cx": "rcx", "dx": "rdx", "bx": "rbx",
    "sp": "rsp", "bp": "rbp", "si": "rsi", "di": "rdi",
    "r8w": "r8", "r9w": "r9", "r10w": "r10", "r11w": "r11",
    "r12w": "r12", "r13w": "r13", "r14w": "r14", "r15w": "r15",
}

REG8L_MAP: Dict[str, str] = {
    "al": "rax", "cl": "rcx", "dl": "rdx", "bl": "rbx",
    "spl": "rsp", "bpl": "rbp", "sil": "rsi", "dil": "rdi",
    "r8b": "r8", "r9b": "r9", "r10b": "r10", "r11b": "r11",
    "r12b": "r12", "r13b": "r13", "r14b": "r14", "r15b": "r15",
}

REG8H_MAP: Dict[str, str] = {
    "ah": "rax", "ch": "rcx", "dh": "rdx", "bh": "rbx",
}

SIZE_TO_CTYPE: Dict[int, str] = {
    1: "uint8_t",
    2: "uint16_t",
    4: "uint32_t",
    8: "uint64_t",
}

SIZE_TO_MASK: Dict[int, str] = {
    1: "0xFFULL",
    2: "0xFFFFULL",
    4: "0xFFFFFFFFULL",
    8: "0xFFFFFFFFFFFFFFFFULL",
}

COND_MAP: Dict[str, str] = {
    "e": "ctx->zf",
    "z": "ctx->zf",
    "ne": "!ctx->zf",
    "nz": "!ctx->zf",
    "b": "ctx->cf",
    "c": "ctx->cf",
    "nae": "ctx->cf",
    "ae": "!ctx->cf",
    "nc": "!ctx->cf",
    "nb": "!ctx->cf",
    "be": "(ctx->cf || ctx->zf)",
    "na": "(ctx->cf || ctx->zf)",
    "a": "(!ctx->cf && !ctx->zf)",
    "nbe": "(!ctx->cf && !ctx->zf)",
    "s": "ctx->sf",
    "ns": "!ctx->sf",
    "o": "ctx->of",
    "no": "!ctx->of",
    "p": "ctx->pf",
    "pe": "ctx->pf",
    "np": "!ctx->pf",
    "po": "!ctx->pf",
    "l": "(ctx->sf != ctx->of)",
    "nge": "(ctx->sf != ctx->of)",
    "ge": "(ctx->sf == ctx->of)",
    "nl": "(ctx->sf == ctx->of)",
    "le": "(ctx->zf || (ctx->sf != ctx->of))",
    "ng": "(ctx->zf || (ctx->sf != ctx->of))",
    "g": "(!ctx->zf && (ctx->sf == ctx->of))",
    "nle": "(!ctx->zf && (ctx->sf == ctx->of))",
}

JCC_COND_MAP: Dict[str, str] = {f"j{k}": v for k, v in COND_MAP.items()}


def func_symbol(va: int) -> str:
    return f"sub_{va:016x}"


def xmm_index(reg_name: str) -> Optional[int]:
    if reg_name.startswith("xmm") and reg_name[3:].isdigit():
        idx = int(reg_name[3:])
        if 0 <= idx < 16:
            return idx
    return None


def read_reg(reg_name: str) -> Optional[Tuple[str, int]]:
    if reg_name in REG64_MAP:
        return f"ctx->{REG64_MAP[reg_name]}", 8
    if reg_name in REG32_MAP:
        return f"static_cast<uint32_t>(ctx->{REG32_MAP[reg_name]})", 4
    if reg_name in REG16_MAP:
        return f"static_cast<uint16_t>(ctx->{REG16_MAP[reg_name]})", 2
    if reg_name in REG8L_MAP:
        return f"static_cast<uint8_t>(ctx->{REG8L_MAP[reg_name]})", 1
    if reg_name in REG8H_MAP:
        return f"static_cast<uint8_t>(ctx->{REG8H_MAP[reg_name]} >> 8)", 1
    return None


def write_reg(reg_name: str, expr: str) -> Optional[str]:
    if reg_name in REG64_MAP:
        return f"ctx->{REG64_MAP[reg_name]} = static_cast<uint64_t>({expr});"
    if reg_name in REG32_MAP:
        # 32-bit writes in x86_64 zero-extend to 64 bits
        return f"ctx->{REG32_MAP[reg_name]} = static_cast<uint64_t>(static_cast<uint32_t>({expr}));"
    if reg_name in REG16_MAP:
        field = REG16_MAP[reg_name]
        return f"ctx->{field} = (ctx->{field} & ~0xFFFFULL) | static_cast<uint16_t>({expr});"
    if reg_name in REG8L_MAP:
        field = REG8L_MAP[reg_name]
        return f"ctx->{field} = (ctx->{field} & ~0xFFULL) | static_cast<uint8_t>({expr});"
    if reg_name in REG8H_MAP:
        field = REG8H_MAP[reg_name]
        return f"ctx->{field} = (ctx->{field} & ~0xFF00ULL) | (static_cast<uint64_t>(static_cast<uint8_t>({expr})) << 8);"
    return None


def format_mem_ea(insn, op) -> str:
    parts: List[str] = []
    mem = op.mem
    if mem.segment != 0:
        seg_name = insn.reg_name(mem.segment)
        if seg_name == "gs" and (mem.base != 0 or mem.index != 0 or mem.disp >= 0x2000):
            parts.append("ctx->gs_base")
        elif seg_name == "fs" and (mem.base != 0 or mem.index != 0 or mem.disp >= 0x2000):
            parts.append("ctx->fs_base")
    if mem.base != 0:
        if mem.base == X86_REG_RIP:
            parts.append(f"0x{insn.address + insn.size:x}ULL")
        else:
            base_name = insn.reg_name(mem.base)
            r = read_reg(base_name)
            parts.append(r[0] if r else f"0ULL /* {base_name} */")
    if mem.index != 0:
        idx_name = insn.reg_name(mem.index)
        r = read_reg(idx_name)
        idx_expr = r[0] if r else f"0ULL /* {idx_name} */"
        parts.append(f"(static_cast<uint64_t>({idx_expr}) * {mem.scale}ULL)" if mem.scale != 1 else f"static_cast<uint64_t>({idx_expr})")
    if mem.disp != 0:
        if mem.disp < 0:
            parts.append(f"static_cast<uint64_t>(-0x{-mem.disp:x}LL)")
        else:
            parts.append(f"0x{mem.disp:x}ULL")
    return " + ".join(parts) if parts else "0ULL"


# Experimental lifter optimisations: OFF by default (they broke boot in 39ec293).
_FAST_STACK = os.environ.get("OUTLAST_FAST_STACK") == "1"
_FAST_FLAGS = os.environ.get("OUTLAST_FAST_FLAGS") == "1"
_FAST_RODATA = os.environ.get("OUTLAST_FAST_RODATA") == "1"
_FAST_TSO = os.environ.get("OUTLAST_FAST_TSO") == "1"
_LOCAL_REGS = os.environ.get("OUTLAST_LOCAL_REGS") == "1"

# Read-only PE section ranges (start_va, end_va) populated by collect_ro_ranges().
_RO_RANGES: List[Tuple[int, int]] = []
# Mapped PE image section ranges (start_va, end_va) for compile-time aligned RIP-relative globals.
_IMG_RW_RANGES: List[Tuple[int, int]] = []
_IMAGE_BASE: int = 0x140000000
_CUR_INSN_PLAIN_MEM: bool = False


def collect_ro_ranges(pe: "pefile.PE") -> List[Tuple[int, int]]:
    """Collect read-only PE section ranges (IMAGE_SCN_MEM_WRITE == 0), excluding the IAT,
    plus writable PE section ranges for compile-time-aligned RIP-relative global access."""
    global _RO_RANGES, _IMG_RW_RANGES, _IMAGE_BASE
    base = pe.OPTIONAL_HEADER.ImageBase
    _IMAGE_BASE = base
    image_scn_mem_write = 0x80000000
    # Exclude IAT directory (index 12) so patched import slots are never treated as immutable.
    iat_lo = iat_hi = 0
    if len(pe.OPTIONAL_HEADER.DATA_DIRECTORY) > 12:
        iat = pe.OPTIONAL_HEADER.DATA_DIRECTORY[12]
        if iat.VirtualAddress and iat.Size:
            iat_lo = base + iat.VirtualAddress
            iat_hi = iat_lo + iat.Size
    ranges: List[Tuple[int, int]] = []
    rw_ranges: List[Tuple[int, int]] = []
    for s in pe.sections:
        name = s.Name.rstrip(b"\0")
        lo = base + s.VirtualAddress
        hi = lo + s.Misc_VirtualSize
        if (s.Characteristics & image_scn_mem_write) != 0:
            rw_ranges.append((lo, hi))
            continue
        if name not in (b".text", b".rdata"):
            continue
        if iat_lo < hi and iat_hi > lo:
            if lo < iat_lo:
                ranges.append((lo, iat_lo))
            if iat_hi < hi:
                ranges.append((iat_hi, hi))
        else:
            ranges.append((lo, hi))
    _RO_RANGES = ranges
    _IMG_RW_RANGES = rw_ranges
    return ranges


def img_rw_aligned_offset(insn, op) -> Optional[int]:
    """Return constant offset from g_mem_base if op is a naturally aligned RIP-relative
    access inside a writable PE section (.data/.bss) within the mapped image span."""
    if not _FAST_RODATA or not _IMG_RW_RANGES or op.type != X86_OP_MEM:
        return None
    mem = op.mem
    if mem.segment != 0 or mem.base != X86_REG_RIP or mem.index != 0:
        return None
    sz = op.size if op.size in (1, 2, 4, 8) else 0
    if sz == 0:
        return None
    target = insn.address + insn.size + mem.disp
    if (target & (sz - 1)) != 0:
        return None
    end = target + sz
    for lo, hi in _IMG_RW_RANGES:
        if lo <= target and end <= hi:
            return target - _IMAGE_BASE
    return None


def rodata_img_offset(insn, op) -> Optional[int]:
    """Return constant offset from g_mem_base if op is a RIP-relative read from a RO PE section."""
    if not _FAST_RODATA or not _RO_RANGES or op.type != X86_OP_MEM:
        return None
    mem = op.mem
    if mem.segment != 0 or mem.base != X86_REG_RIP or mem.index != 0:
        return None
    sz = op.size if op.size in (1, 2, 4, 8, 16) else 8
    target = insn.address + insn.size + mem.disp
    end = target + sz
    for lo, hi in _RO_RANGES:
        if lo <= target and end <= hi:
            return target - _IMAGE_BASE
    return None


def _has_lock_prefix(insn) -> bool:
    """True iff instruction actually has an x86 LOCK prefix (0xF0).
    Uses Capstone's decoded prefix[0] instead of scanning raw bytes[:4],
    which falsely matched ModR/M/disp byte 0xF0 (e.g. cmp esi, eax = 3b f0)."""
    return (len(insn.prefix) > 0 and insn.prefix[0] == 0xF0) or insn.mnemonic.startswith("lock ")


def is_stack_mem(insn, op) -> bool:
    if not _FAST_STACK:
        return False
    if op.type != X86_OP_MEM:
        return False
    if _has_lock_prefix(insn):
        return False
    mem = op.mem
    if mem.segment != 0 or mem.index != 0 or mem.base == 0:
        return False
    return insn.reg_name(mem.base) == "rsp"


def read_op(insn, op, imm_size: Optional[int] = None) -> Optional[str]:
    if op.type == X86_OP_REG:
        r = read_reg(insn.reg_name(op.reg))
        return r[0] if r else None
    if op.type == X86_OP_IMM:
        sz = imm_size if imm_size in (1, 2, 4, 8) else (op.size if op.size in (1, 2, 4, 8) else 8)
        mask = (1 << (sz * 8)) - 1
        val = op.imm & mask
        return f"0x{val:x}ULL"
    if op.type == X86_OP_MEM:
        ctype = SIZE_TO_CTYPE.get(op.size, "uint64_t")
        ro_off = rodata_img_offset(insn, op)
        if ro_off is not None:
            return f"outlast::mem_read_img_ro<{ctype}>(0x{ro_off:x}ULL)"
        rw_off = img_rw_aligned_offset(insn, op)
        if rw_off is not None:
            return f"outlast::mem_read_img_rw_aligned<{ctype}>(0x{rw_off:x}ULL)"
        ea = format_mem_ea(insn, op)
        if is_stack_mem(insn, op):
            return f"outlast::stack_read<{ctype}>({ea})"
        if _CUR_INSN_PLAIN_MEM:
            return f"outlast::mem_read_relaxed<{ctype}>({ea})"
        return f"outlast::mem_read<{ctype}>({ea})"
    return None


def write_op(insn, op, expr: str) -> Optional[str]:
    if op.type == X86_OP_REG:
        return write_reg(insn.reg_name(op.reg), expr)
    if op.type == X86_OP_MEM:
        ctype = SIZE_TO_CTYPE.get(op.size, "uint64_t")
        rw_off = img_rw_aligned_offset(insn, op)
        if rw_off is not None:
            return f"outlast::mem_write_img_rw_aligned<{ctype}>(0x{rw_off:x}ULL, static_cast<{ctype}>({expr}));"
        ea = format_mem_ea(insn, op)
        if is_stack_mem(insn, op):
            return f"outlast::stack_write<{ctype}>({ea}, static_cast<{ctype}>({expr}));"
        if _CUR_INSN_PLAIN_MEM:
            return f"outlast::mem_write_relaxed<{ctype}>({ea}, static_cast<{ctype}>({expr}));"
        return f"outlast::mem_write<{ctype}>({ea}, static_cast<{ctype}>({expr}));"
    return None


def lift_sse(insn, mnem: str, ops) -> Optional[List[str]]:
    out: List[str] = []
    # 16-byte XMM moves
    if mnem in ("movaps", "movups", "movapd", "movupd", "movdqa", "movdqu", "lddqu") and len(ops) == 2:
        if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG:
            d, s = xmm_index(insn.reg_name(ops[0].reg)), xmm_index(insn.reg_name(ops[1].reg))
            if d is not None and s is not None:
                out.append(f"    ctx->xmm[{d}] = ctx->xmm[{s}];")
                return out
        if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_MEM:
            d = xmm_index(insn.reg_name(ops[0].reg))
            if d is not None:
                ea = format_mem_ea(insn, ops[1])
                out.append(f"    std::memcpy(&ctx->xmm[{d}], outlast::mem_translate({ea}), 16);")
                return out
        if ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG:
            s = xmm_index(insn.reg_name(ops[1].reg))
            if s is not None:
                ea = format_mem_ea(insn, ops[0])
                out.append(f"    std::memcpy(outlast::mem_translate({ea}), &ctx->xmm[{s}], 16);")
                return out

    # Scalar float/double moves
    if mnem in ("movss", "movsd") and len(ops) == 2:
        is_sd = mnem == "movsd"
        ftype = "double" if is_sd else "float"
        farr = "f64" if is_sd else "f32"
        sz = 8 if is_sd else 4
        if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG:
            d, s = xmm_index(insn.reg_name(ops[0].reg)), xmm_index(insn.reg_name(ops[1].reg))
            if d is not None and s is not None:
                out.append(f"    ctx->xmm[{d}].{farr}[0] = ctx->xmm[{s}].{farr}[0];")
                return out
        if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_MEM:
            d = xmm_index(insn.reg_name(ops[0].reg))
            if d is not None:
                ea = format_mem_ea(insn, ops[1])
                out.append(f"    ctx->xmm[{d}].u64[0] = 0; ctx->xmm[{d}].u64[1] = 0;")
                out.append(f"    ctx->xmm[{d}].{farr}[0] = outlast::mem_read<{ftype}>({ea});")
                return out
        if ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG:
            s = xmm_index(insn.reg_name(ops[1].reg))
            if s is not None:
                ea = format_mem_ea(insn, ops[0])
                out.append(f"    outlast::mem_write<{ftype}>({ea}, ctx->xmm[{s}].{farr}[0]);")
                return out
        _ = sz

    # movd / movq
    if mnem in ("movd", "movq") and len(ops) == 2:
        is_q = (mnem == "movq") or (ops[0].size == 8) or (ops[1].size == 8)
        if ops[0].type == X86_OP_REG:
            d_xmm = xmm_index(insn.reg_name(ops[0].reg))
            if d_xmm is not None:
                if ops[1].type == X86_OP_REG:
                    s_xmm = xmm_index(insn.reg_name(ops[1].reg))
                    if s_xmm is not None:
                        out.append(f"    ctx->xmm[{d_xmm}].u64[0] = ctx->xmm[{s_xmm}].u64[0]; ctx->xmm[{d_xmm}].u64[1] = 0;")
                        return out
                src = read_op(insn, ops[1])
                if src is not None:
                    cast = "uint64_t" if is_q else "uint32_t"
                    out.append(f"    ctx->xmm[{d_xmm}].u64[0] = static_cast<{cast}>({src}); ctx->xmm[{d_xmm}].u64[1] = 0;")
                    return out
            else:
                s_xmm = xmm_index(insn.reg_name(ops[1].reg)) if ops[1].type == X86_OP_REG else None
                if s_xmm is not None:
                    expr = f"ctx->xmm[{s_xmm}].u64[0]" if is_q else f"ctx->xmm[{s_xmm}].u32[0]"
                    dst = write_op(insn, ops[0], expr)
                    if dst is not None:
                        out.append(f"    {dst}")
                        return out
        elif ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG:
            s_xmm = xmm_index(insn.reg_name(ops[1].reg))
            if s_xmm is not None:
                ea = format_mem_ea(insn, ops[0])
                if is_q:
                    out.append(f"    outlast::mem_write<uint64_t>({ea}, ctx->xmm[{s_xmm}].u64[0]);")
                else:
                    out.append(f"    outlast::mem_write<uint32_t>({ea}, ctx->xmm[{s_xmm}].u32[0]);")
                return out

    # Bitwise XMM logic
    if mnem in ("xorps", "xorpd", "pxor", "andps", "andpd", "pand", "orps", "orpd", "por") and len(ops) == 2:
        d = xmm_index(insn.reg_name(ops[0].reg)) if ops[0].type == X86_OP_REG else None
        if d is not None:
            if mnem in ("xorps", "xorpd", "pxor") and ops[1].type == X86_OP_REG and ops[0].reg == ops[1].reg:
                out.append(f"    ctx->xmm[{d}].u64[0] = 0; ctx->xmm[{d}].u64[1] = 0;")
                return out
            op_sym = "^" if "xor" in mnem else ("&" if "and" in mnem else "|")
            if ops[1].type == X86_OP_REG:
                s = xmm_index(insn.reg_name(ops[1].reg))
                if s is not None:
                    out.append(f"    ctx->xmm[{d}].u64[0] {op_sym}= ctx->xmm[{s}].u64[0];")
                    out.append(f"    ctx->xmm[{d}].u64[1] {op_sym}= ctx->xmm[{s}].u64[1];")
                    return out
            elif ops[1].type == X86_OP_MEM:
                ea = format_mem_ea(insn, ops[1])
                out.append("    {")
                out.append("        outlast::XMMReg _tmp{};")
                out.append(f"        std::memcpy(&_tmp, outlast::mem_translate({ea}), 16);")
                out.append(f"        ctx->xmm[{d}].u64[0] {op_sym}= _tmp.u64[0];")
                out.append(f"        ctx->xmm[{d}].u64[1] {op_sym}= _tmp.u64[1];")
                out.append("    }")
                return out

    # Scalar float/double arithmetic
    scalar_arith = {
        "addss": ("float", "f32", "+"), "subss": ("float", "f32", "-"),
        "mulss": ("float", "f32", "*"), "divss": ("float", "f32", "/"),
        "addsd": ("double", "f64", "+"), "subsd": ("double", "f64", "-"),
        "mulsd": ("double", "f64", "*"), "divsd": ("double", "f64", "/"),
    }
    if mnem in scalar_arith and len(ops) == 2 and ops[0].type == X86_OP_REG:
        d = xmm_index(insn.reg_name(ops[0].reg))
        ftype, farr, op_sym = scalar_arith[mnem]
        if d is not None:
            if ops[1].type == X86_OP_REG:
                s = xmm_index(insn.reg_name(ops[1].reg))
                if s is not None:
                    out.append(f"    ctx->xmm[{d}].{farr}[0] = ctx->xmm[{d}].{farr}[0] {op_sym} ctx->xmm[{s}].{farr}[0];")
                    return out
            elif ops[1].type == X86_OP_MEM:
                ea = format_mem_ea(insn, ops[1])
                out.append(f"    ctx->xmm[{d}].{farr}[0] = ctx->xmm[{d}].{farr}[0] {op_sym} outlast::mem_read<{ftype}>({ea});")
                return out

    if mnem in ("sqrtss", "sqrtsd") and len(ops) == 2 and ops[0].type == X86_OP_REG:
        d = xmm_index(insn.reg_name(ops[0].reg))
        is_sd = mnem == "sqrtsd"
        ftype = "double" if is_sd else "float"
        farr = "f64" if is_sd else "f32"
        if d is not None:
            if ops[1].type == X86_OP_REG:
                s = xmm_index(insn.reg_name(ops[1].reg))
                if s is not None:
                    out.append(f"    ctx->xmm[{d}].{farr}[0] = std::sqrt(ctx->xmm[{s}].{farr}[0]);")
                    return out
            elif ops[1].type == X86_OP_MEM:
                ea = format_mem_ea(insn, ops[1])
                out.append(f"    ctx->xmm[{d}].{farr}[0] = std::sqrt(outlast::mem_read<{ftype}>({ea}));")
                return out

    if mnem in ("minss", "maxss", "minsd", "maxsd") and len(ops) == 2 and ops[0].type == X86_OP_REG:
        d = xmm_index(insn.reg_name(ops[0].reg))
        is_sd = mnem.endswith("sd")
        is_min = mnem.startswith("min")
        ftype = "double" if is_sd else "float"
        farr = "f64" if is_sd else "f32"
        fn = "std::min" if is_min else "std::max"
        if d is not None:
            if ops[1].type == X86_OP_REG:
                s = xmm_index(insn.reg_name(ops[1].reg))
                if s is not None:
                    out.append(f"    ctx->xmm[{d}].{farr}[0] = {fn}(ctx->xmm[{d}].{farr}[0], ctx->xmm[{s}].{farr}[0]);")
                    return out
            elif ops[1].type == X86_OP_MEM:
                ea = format_mem_ea(insn, ops[1])
                out.append(f"    ctx->xmm[{d}].{farr}[0] = {fn}(ctx->xmm[{d}].{farr}[0], outlast::mem_read<{ftype}>({ea}));")
                return out

    # Conversions
    if mnem == "cvtdq2ps" and len(ops) == 2 and ops[0].type == X86_OP_REG:
        d = xmm_index(insn.reg_name(ops[0].reg))
        if d is not None:
            if ops[1].type == X86_OP_REG:
                s = xmm_index(insn.reg_name(ops[1].reg))
                if s is not None:
                    out.append(f"    for (int _i = 0; _i < 4; ++_i) ctx->xmm[{d}].f32[_i] = static_cast<float>(static_cast<int32_t>(ctx->xmm[{s}].u32[_i]));")
                    return out
            elif ops[1].type == X86_OP_MEM:
                ea = format_mem_ea(insn, ops[1])
                out.append("    { outlast::XMMReg _tmp{}; std::memcpy(&_tmp, outlast::mem_translate(" + ea + "), 16);")
                out.append(f"      for (int _i = 0; _i < 4; ++_i) ctx->xmm[{d}].f32[_i] = static_cast<float>(static_cast<int32_t>(_tmp.u32[_i])); }}")
                return out

    if mnem in ("cvtsi2ss", "cvtsi2sd") and len(ops) == 2 and ops[0].type == X86_OP_REG:
        d = xmm_index(insn.reg_name(ops[0].reg))
        src = read_op(insn, ops[1])
        is_sd = mnem == "cvtsi2sd"
        ftype = "double" if is_sd else "float"
        farr = "f64" if is_sd else "f32"
        itype = "int64_t" if ops[1].size == 8 else "int32_t"
        if d is not None and src is not None:
            out.append(f"    ctx->xmm[{d}].{farr}[0] = static_cast<{ftype}>(static_cast<{itype}>({src}));")
            return out

    if mnem in ("cvtss2si", "cvttss2si", "cvtsd2si", "cvttsd2si") and len(ops) == 2 and ops[0].type == X86_OP_REG:
        is_sd = "sd" in mnem
        ftype = "double" if is_sd else "float"
        farr = "f64" if is_sd else "f32"
        itype = "int64_t" if ops[0].size == 8 else "int32_t"
        val_expr = None
        if ops[1].type == X86_OP_REG:
            s = xmm_index(insn.reg_name(ops[1].reg))
            if s is not None:
                val_expr = f"ctx->xmm[{s}].{farr}[0]"
        elif ops[1].type == X86_OP_MEM:
            val_expr = f"outlast::mem_read<{ftype}>({format_mem_ea(insn, ops[1])})"
        if val_expr is not None:
            dst = write_op(insn, ops[0], f"static_cast<{itype}>({val_expr})")
            if dst is not None:
                out.append(f"    {dst}")
                return out

    if mnem in ("cvtss2sd", "cvtsd2ss") and len(ops) == 2 and ops[0].type == X86_OP_REG:
        d = xmm_index(insn.reg_name(ops[0].reg))
        to_sd = mnem == "cvtss2sd"
        dst_t, dst_arr = ("double", "f64") if to_sd else ("float", "f32")
        src_t, src_arr = ("float", "f32") if to_sd else ("double", "f64")
        if d is not None:
            if ops[1].type == X86_OP_REG:
                s = xmm_index(insn.reg_name(ops[1].reg))
                if s is not None:
                    out.append(f"    ctx->xmm[{d}].{dst_arr}[0] = static_cast<{dst_t}>(ctx->xmm[{s}].{src_arr}[0]);")
                    return out
            elif ops[1].type == X86_OP_MEM:
                ea = format_mem_ea(insn, ops[1])
                out.append(f"    ctx->xmm[{d}].{dst_arr}[0] = static_cast<{dst_t}>(outlast::mem_read<{src_t}>({ea}));")
                return out

    if mnem in ("ucomiss", "comiss", "ucomisd", "comisd") and len(ops) == 2 and ops[0].type == X86_OP_REG:
        d = xmm_index(insn.reg_name(ops[0].reg))
        is_sd = mnem.endswith("sd")
        ftype = "double" if is_sd else "float"
        farr = "f64" if is_sd else "f32"
        rhs_expr = None
        if ops[1].type == X86_OP_REG:
            s = xmm_index(insn.reg_name(ops[1].reg))
            if s is not None:
                rhs_expr = f"ctx->xmm[{s}].{farr}[0]"
        elif ops[1].type == X86_OP_MEM:
            rhs_expr = f"outlast::mem_read<{ftype}>({format_mem_ea(insn, ops[1])})"
        if d is not None and rhs_expr is not None:
            out.append("    {")
            out.append(f"        const {ftype} _fa = ctx->xmm[{d}].{farr}[0];")
            out.append(f"        const {ftype} _fb = {rhs_expr};")
            out.append("        ctx->of = 0; ctx->sf = 0;")
            out.append("        if (std::isnan(_fa) || std::isnan(_fb)) { ctx->zf = 1; ctx->pf = 1; ctx->cf = 1; }")
            out.append("        else { ctx->pf = 0; ctx->zf = (_fa == _fb) ? 1 : 0; ctx->cf = (_fa < _fb) ? 1 : 0; }")
            out.append("    }")
            return out

    r = lift_packed_sse(insn, mnem, ops)
    if r is not None:
        return r

    return None


def _xmm_src(insn, op) -> Optional[List[str]]:
    """Lines defining `const outlast::XMMReg _s` from an xmm register or memory operand."""
    if op.type == X86_OP_REG:
        s = xmm_index(insn.reg_name(op.reg))
        if s is None:
            return None
        return [f"        const outlast::XMMReg _s = ctx->xmm[{s}];"]
    if op.type == X86_OP_MEM:
        ea = format_mem_ea(insn, op)
        n = op.size if op.size in (1, 2, 4, 8, 16) else 16
        return ["        outlast::XMMReg _s{};",
                f"        std::memcpy(&_s, outlast::mem_translate({ea}), {n});"]
    return None


_CMP_PRED = {"eq": "a == b", "lt": "a < b", "le": "a <= b", "unord": "(a != a) || (b != b)",
             "neq": "!(a == b)", "nlt": "!(a < b)", "nle": "!(a <= b)", "ord": "(a == a) && (b == b)"}
_I32 = ("(f != f || f >= 2147483648.0f || f < -2147483648.0f) ? INT32_MIN : static_cast<int32_t>(f)")


def lift_packed_sse(insn, mnem: str, ops) -> Optional[List[str]]:
    """Packed single-precision SSE and a few misc instructions (generic, source copied first)."""
    out: List[str] = []

    if mnem in ("prefetcht0", "prefetcht1", "prefetcht2", "prefetchnta", "prefetchw", "cli", "sti", "hlt", "pause", "lfence", "sfence", "mfence"):
        return out
    if mnem == "leave":
        out.append("    ctx->rsp = ctx->rbp; ctx->rbp = outlast::mem_read_plain<uint64_t>(ctx->rsp); ctx->rsp += 8;")
        return out
    if mnem == "cld":
        return ["    ctx->df = 0;"]
    if mnem == "std":
        return ["    ctx->df = 1;"]
    if mnem == "clc":
        return ["    ctx->cf = 0;"]
    if mnem == "stc":
        return ["    ctx->cf = 1;"]
    if mnem == "cmc":
        return ["    ctx->cf ^= 1;"]
    if mnem == "lahf":
        return ["    { const uint64_t _f = (ctx->sf << 7) | (ctx->zf << 6) | (ctx->pf << 2) | 2ULL | ctx->cf;",
                "      ctx->rax = (ctx->rax & ~0xFF00ULL) | (_f << 8); }"]
    if mnem == "sahf":
        return ["    { const uint64_t _f = (ctx->rax >> 8) & 0xFF; ctx->sf = (_f >> 7) & 1; ctx->zf = (_f >> 6) & 1;",
                "      ctx->pf = (_f >> 2) & 1; ctx->cf = _f & 1; }"]
    if mnem == "stmxcsr" and len(ops) == 1 and ops[0].type == X86_OP_MEM:
        return [f"    outlast::mem_write<uint32_t>({format_mem_ea(insn, ops[0])}, ctx->mxcsr);"]
    if mnem == "ldmxcsr" and len(ops) == 1 and ops[0].type == X86_OP_MEM:
        return [f"    ctx->mxcsr = outlast::mem_read<uint32_t>({format_mem_ea(insn, ops[0])});"]

    if len(ops) < 2 or ops[0].type != X86_OP_REG:
        return None
    d = xmm_index(insn.reg_name(ops[0].reg))

    # movmskps r32, xmm
    if mnem == "movmskps" and d is None and ops[1].type == X86_OP_REG:
        s = xmm_index(insn.reg_name(ops[1].reg))
        if s is not None:
            expr = " | ".join(f"((ctx->xmm[{s}].u32[{i}] >> 31) << {i})" for i in range(4))
            dst = write_op(insn, ops[0], f"static_cast<uint64_t>({expr})")
            if dst:
                return [f"    {dst}"]
        return None
    if d is None:
        return None

    def block(body: List[str], src=None) -> List[str]:
        res = ["    {"]
        if src is not None:
            res.extend(src)
        res.extend(body)
        res.append("    }")
        return res

    src = _xmm_src(insn, ops[1]) if ops[1].type in (X86_OP_REG, X86_OP_MEM) else None
    D = f"ctx->xmm[{d}]"

    ps_arith = {"addps": "a + b", "subps": "a - b", "mulps": "a * b", "divps": "a / b",
                "minps": "(a < b) ? a : b", "maxps": "(a > b) ? a : b"}
    if mnem in ps_arith and src:
        body = [f"        for (int _i = 0; _i < 4; ++_i) {{ const float a = {D}.f32[_i]; const float b = _s.f32[_i]; {D}.f32[_i] = {ps_arith[mnem]}; }}"]
        return block(body, src)

    if mnem in ("rcpps", "rsqrtps", "sqrtps") and src:
        e = {"rcpps": "1.0f / _s.f32[_i]", "rsqrtps": "1.0f / std::sqrt(_s.f32[_i])", "sqrtps": "std::sqrt(_s.f32[_i])"}[mnem]
        return block([f"        for (int _i = 0; _i < 4; ++_i) {D}.f32[_i] = {e};"], src)
    if mnem in ("rcpss", "rsqrtss") and src:
        e = "1.0f / _s.f32[0]" if mnem == "rcpss" else "1.0f / std::sqrt(_s.f32[0])"
        return block([f"        {D}.f32[0] = {e};"], src)

    if mnem == "shufps" and src and len(ops) == 3 and ops[2].type == X86_OP_IMM:
        imm = ops[2].imm & 0xFF
        body = [f"        const outlast::XMMReg _d = {D};",
                f"        {D}.f32[0] = _d.f32[{imm & 3}]; {D}.f32[1] = _d.f32[{(imm >> 2) & 3}];",
                f"        {D}.f32[2] = _s.f32[{(imm >> 4) & 3}]; {D}.f32[3] = _s.f32[{(imm >> 6) & 3}];"]
        return block(body, src)
    if mnem in ("unpcklps", "unpckhps") and src:
        o = 0 if mnem == "unpcklps" else 2
        body = [f"        const outlast::XMMReg _d = {D};",
                f"        {D}.f32[0] = _d.f32[{o}]; {D}.f32[1] = _s.f32[{o}]; {D}.f32[2] = _d.f32[{o + 1}]; {D}.f32[3] = _s.f32[{o + 1}];"]
        return block(body, src)
    if mnem == "movhlps" and src:
        return block([f"        {D}.u64[0] = _s.u64[1];"], src)
    if mnem == "movlhps" and src:
        return block([f"        {D}.u64[1] = _s.u64[0];"], src)

    m = None
    if mnem.startswith("cmp") and (mnem.endswith("ps") or mnem.endswith("ss")):
        pred = mnem[3:-2]
        if pred in _CMP_PRED:
            m = pred
    if m and src:
        n = 4 if mnem.endswith("ps") else 1
        body = [f"        for (int _i = 0; _i < {n}; ++_i) {{ const float a = {D}.f32[_i]; const float b = _s.f32[_i];",
                f"            {D}.u32[_i] = ({_CMP_PRED[m]}) ? 0xFFFFFFFFU : 0U; }}"]
        return block(body, src)

    if mnem == "cvtps2pd" and src:
        return block([f"        const float _a = _s.f32[0], _b = _s.f32[1]; {D}.f64[0] = _a; {D}.f64[1] = _b;"], src)
    if mnem == "cvtdq2pd" and src:
        return block([f"        const int32_t _a = static_cast<int32_t>(_s.u32[0]), _b = static_cast<int32_t>(_s.u32[1]); {D}.f64[0] = _a; {D}.f64[1] = _b;"], src)
    if mnem in ("cvtps2dq", "cvttps2dq") and src:
        rnd = "std::nearbyint(_s.f32[_i])" if mnem == "cvtps2dq" else "_s.f32[_i]"
        body = [f"        for (int _i = 0; _i < 4; ++_i) {{ const float f = {rnd}; {D}.u32[_i] = static_cast<uint32_t>({_I32}); }}"]
        return block(body, src)

    if mnem in ("punpcklbw", "punpcklwd") and src:
        if mnem == "punpcklbw":
            body = [f"        const outlast::XMMReg _d = {D};",
                    f"        for (int _i = 0; _i < 8; ++_i) {{ {D}.u8[2*_i] = _d.u8[_i]; {D}.u8[2*_i+1] = _s.u8[_i]; }}"]
        else:
            body = [f"        const outlast::XMMReg _d = {D};",
                    f"        for (int _i = 0; _i < 4; ++_i) {{ {D}.u16[2*_i] = _d.u16[_i]; {D}.u16[2*_i+1] = _s.u16[_i]; }}"]
        return block(body, src)
    if mnem == "packssdw" and src:
        sat = "static_cast<uint16_t>(static_cast<int16_t>(v > 32767 ? 32767 : (v < -32768 ? -32768 : v)))"
        body = [f"        const outlast::XMMReg _d = {D};",
                "        for (int _i = 0; _i < 4; ++_i) { int32_t v = static_cast<int32_t>(_d.u32[_i]); "
                f"{D}.u16[_i] = {sat}; v = static_cast<int32_t>(_s.u32[_i]); {D}.u16[4+_i] = {sat}; }}"]
        return block(body, src)
    if mnem in ("pslld", "psrld", "psrad") and len(ops) == 2:
        if ops[1].type == X86_OP_IMM:
            cnt = f"{ops[1].imm & 0xFF}U"
            pre = None
        else:
            pre = _xmm_src(insn, ops[1])
            cnt = "(_s.u64[0] > 255 ? 255U : static_cast<unsigned>(_s.u64[0]))"
        if mnem == "pslld":
            e = f"(_c > 31 ? 0U : ({D}.u32[_i] << _c))"
        elif mnem == "psrld":
            e = f"(_c > 31 ? 0U : ({D}.u32[_i] >> _c))"
        else:
            e = f"static_cast<uint32_t>(static_cast<int32_t>({D}.u32[_i]) >> (_c > 31 ? 31 : _c))"
        body = [f"        const unsigned _c = {cnt};",
                f"        for (int _i = 0; _i < 4; ++_i) {D}.u32[_i] = {e};"]
        return block(body, pre)

    return None


def lift_instruction(
    insn,
    func_start: int,
    func_end: int,
    known_funcs: Set[int],
    local_labels: Set[int],
) -> List[str]:
    mnem = insn.mnemonic
    ops = insn.operands
    out: List[str] = []

    if insn.address in local_labels:
        out.append(f"L_{insn.address:016x}:")

    if insn.address in (0x1400c172a, 0x1400a9650):
        out.append("    { void outlast_trace_assert_state(const outlast::CPUContext*, uint64_t) __attribute__((weak)); if (outlast_trace_assert_state) outlast_trace_assert_state(ctx, 0x%xULL); }" % insn.address)

    # Lift LOCK-prefixed instructions as their plain form (not yet atomic).
    if mnem.startswith("lock "):
        mnem = mnem[5:]

    if mnem.startswith(("repe ", "repne ", "repz ", "repnz ")) and mnem.split()[1][:4] in ("scas", "cmps"):
        prefix, op = mnem.split()
        step = {"b": 1, "w": 2, "d": 4, "q": 8}[op[-1]]
        ctype = SIZE_TO_CTYPE[step]
        stop = "ctx->zf" if prefix in ("repne", "repnz") else "!ctx->zf"
        delta = f"ctx->df ? -{step}ULL : {step}ULL"
        if op.startswith("scas"):
            a = f"static_cast<{ctype}>(ctx->rax)"
            move = f"ctx->rdi += {delta};"
        else:
            a = f"outlast::mem_read<{ctype}>(ctx->rsi)"
            move = f"ctx->rsi += {delta}; ctx->rdi += {delta};"
        out.append(f"    while (ctx->rcx != 0) {{ const uint64_t _a = static_cast<uint64_t>({a}); "
                   f"const uint64_t _b = static_cast<uint64_t>(outlast::mem_read<{ctype}>(ctx->rdi)); "
                   f"ctx->update_flags_sub(_a, _b, _a - _b, {step * 8}U); {move} --ctx->rcx; if ({stop}) break; }}")
        return out

    # One-operand MUL / IMUL: widening multiply into rdx:rax (or ax).
    if mnem in ("mul", "imul") and len(ops) == 1:
        sz = ops[0].size
        src = read_op(insn, ops[0])
        if src is not None and sz in (1, 2, 4, 8):
            bits = sz * 8
            signed = mnem == "imul"
            ut = f"uint{bits}_t"
            st = f"int{bits}_t"
            wide = "__int128" if signed else "unsigned __int128"
            conv = (lambda x: f"static_cast<{wide}>(static_cast<{st if signed else ut}>({x}))")
            out.append("    {")
            out.append(f"        const unsigned __int128 _p = static_cast<unsigned __int128>({conv('ctx->rax')} * {conv(src)});")
            out.append(f"        const {ut} _lo = static_cast<{ut}>(_p);")
            out.append(f"        const {ut} _hi = static_cast<{ut}>(_p >> {bits});")
            if signed:
                out.append(f"        ctx->cf = ctx->of = (_hi != static_cast<{ut}>(static_cast<{st}>(_lo) < 0 ? -1 : 0)) ? 1 : 0;")
            else:
                out.append("        ctx->cf = ctx->of = (_hi != 0) ? 1 : 0;")
            if sz == 1:
                out.append("        ctx->rax = (ctx->rax & ~0xFFFFULL) | static_cast<uint16_t>(_p);")
                out.append("        (void)_lo; (void)_hi;")
            elif sz == 2:
                out.append("        ctx->rax = (ctx->rax & ~0xFFFFULL) | _lo; ctx->rdx = (ctx->rdx & ~0xFFFFULL) | _hi;")
            else:
                out.append("        ctx->rax = _lo; ctx->rdx = _hi;")
            out.append("    }")
            return out

    if mnem in ("nop", "int3", "endbr64"):
        return out

    if mnem == "ud2":
        out.append("    return;")
        return out

    if mnem in ("ret", "rep ret", "repz ret", "retq"):
        if len(ops) == 1 and ops[0].type == X86_OP_IMM:
            imm = ops[0].imm & 0xFFFF
            out.append(f"    ctx->rsp += {8 + imm}ULL;")
        else:
            out.append("    ctx->rsp += 8;")
        out.append("    return;")
        return out

    if mnem == "push" and len(ops) == 1:
        val = read_op(insn, ops[0], 8)
        if val is not None:
            wr_fn = "stack_write" if _FAST_STACK else "mem_write_plain"
            out.append(f"    {{ const uint64_t _pv = static_cast<uint64_t>({val}); ctx->rsp -= 8; outlast::{wr_fn}<uint64_t>(ctx->rsp, _pv); }}")
            return out

    if mnem == "pop" and len(ops) == 1:
        rd_fn = "stack_read" if _FAST_STACK else "mem_read_plain"
        dst = write_op(insn, ops[0], f"outlast::{rd_fn}<uint64_t>(ctx->rsp)")
        if dst is not None:
            out.append(f"    {dst}")
            if not (ops[0].type == X86_OP_REG and insn.reg_name(ops[0].reg) == "rsp"):
                out.append("    ctx->rsp += 8;")
            return out

    if mnem in ("mov", "movabs") and len(ops) == 2:
        src = read_op(insn, ops[1], ops[0].size)
        dst = write_op(insn, ops[0], src) if src is not None else None
        if dst is not None:
            out.append(f"    {dst}")
            return out

    if mnem == "movzx" and len(ops) == 2:
        src = read_op(insn, ops[1])
        dst = write_op(insn, ops[0], src) if src is not None else None
        if dst is not None:
            out.append(f"    {dst}")
            return out

    if mnem in ("movsx", "movsxd") and len(ops) == 2:
        src = read_op(insn, ops[1])
        if src is not None:
            stype = {1: "int8_t", 2: "int16_t", 4: "int32_t"}.get(ops[1].size, "int32_t")
            dtype = "int64_t" if ops[0].size == 8 else ("int32_t" if ops[0].size == 4 else "int16_t")
            dst = write_op(insn, ops[0], f"static_cast<{dtype}>(static_cast<{stype}>({src}))")
            if dst is not None:
                out.append(f"    {dst}")
                return out

    if mnem == "lea" and len(ops) == 2 and ops[1].type == X86_OP_MEM:
        ea = format_mem_ea(insn, ops[1])
        dst = write_op(insn, ops[0], ea)
        if dst is not None:
            out.append(f"    {dst}")
            return out

    if mnem in ("cdq", "cltd"):
        out.append("    ctx->rdx = (static_cast<int32_t>(ctx->rax) < 0) ? 0xFFFFFFFFULL : 0ULL;")
        return out
    if mnem in ("cqo", "cqto"):
        out.append("    ctx->rdx = (static_cast<int64_t>(ctx->rax) < 0) ? 0xFFFFFFFFFFFFFFFFULL : 0ULL;")
        return out
    if mnem in ("cdqe", "cltq"):
        out.append("    ctx->rax = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(ctx->rax)));")
        return out
    if mnem == "cwde":
        out.append("    ctx->rax = static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(ctx->rax))));")
        return out
    if mnem == "cbw":
        out.append("    ctx->rax = (ctx->rax & ~0xFFFFULL) | static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(ctx->rax)));")
        return out

    if mnem in ("inc", "dec") and len(ops) == 1:
        bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
        val = read_op(insn, ops[0])
        if val is not None:
            op_sym = "+" if mnem == "inc" else "-"
            fn = "update_flags_inc" if mnem == "inc" else "update_flags_dec"
            out.append("    {")
            out.append(f"        const uint64_t _a = static_cast<uint64_t>({val});")
            out.append(f"        const uint64_t _r = _a {op_sym} 1ULL;")
            dst = write_op(insn, ops[0], "_r")
            if dst is not None:
                out.append(f"        {dst}")
                out.append(f"        ctx->{fn}(_a, _r, {bits}U);")
                out.append("    }")
                return out

    if mnem == "neg" and len(ops) == 1:
        bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
        val = read_op(insn, ops[0])
        if val is not None:
            out.append("    {")
            out.append(f"        const uint64_t _a = static_cast<uint64_t>({val});")
            out.append("        const uint64_t _r = 0ULL - _a;")
            dst = write_op(insn, ops[0], "_r")
            if dst is not None:
                out.append(f"        {dst}")
                out.append(f"        ctx->update_flags_sub(0ULL, _a, _r, {bits}U);")
                out.append("    }")
                return out

    if mnem == "not" and len(ops) == 1:
        val = read_op(insn, ops[0])
        if val is not None:
            dst = write_op(insn, ops[0], f"~static_cast<uint64_t>({val})")
            if dst is not None:
                out.append(f"    {dst}")
                return out

    if mnem in ("xor", "and", "or", "add", "sub", "adc", "sbb") and len(ops) == 2:
        bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
        lhs = read_op(insn, ops[0])
        rhs = read_op(insn, ops[1], ops[0].size)
        if lhs is not None and rhs is not None:
            if mnem == "xor" and ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg == ops[1].reg:
                dst = write_op(insn, ops[0], "0ULL")
                if dst is not None:
                    out.append(f"    {dst}")
                    out.append(f"    ctx->update_flags_logic(0ULL, {bits}U);")
                    return out
            out.append("    {")
            out.append(f"        const uint64_t _a = static_cast<uint64_t>({lhs});")
            out.append(f"        const uint64_t _b = static_cast<uint64_t>({rhs});")
            if mnem == "adc":
                out.append("        const uint64_t _c = ctx->cf ? 1ULL : 0ULL;")
                out.append("        const uint64_t _r = _a + _b + _c;")
                dst = write_op(insn, ops[0], "_r")
                if dst is not None:
                    out.append(f"        {dst}")
                    out.append(f"        ctx->update_flags_adc(_a, _b, _c, _r, {bits}U);")
                    out.append("    }")
                    return out
            elif mnem == "sbb":
                out.append("        const uint64_t _c = ctx->cf ? 1ULL : 0ULL;")
                out.append("        const uint64_t _r = _a - _b - _c;")
                dst = write_op(insn, ops[0], "_r")
                if dst is not None:
                    out.append(f"        {dst}")
                    out.append(f"        ctx->update_flags_sbb(_a, _b, _c, _r, {bits}U);")
                    out.append("    }")
                    return out
            else:
                op_sym = {"xor": "^", "and": "&", "or": "|", "add": "+", "sub": "-"}[mnem]
                out.append(f"        const uint64_t _r = _a {op_sym} _b;")
                dst = write_op(insn, ops[0], "_r")
                if dst is not None:
                    out.append(f"        {dst}")
                    if mnem == "add":
                        out.append(f"        ctx->update_flags_add(_a, _b, _r, {bits}U);")
                    elif mnem == "sub":
                        out.append(f"        ctx->update_flags_sub(_a, _b, _r, {bits}U);")
                    else:
                        out.append(f"        ctx->update_flags_logic(_r, {bits}U);")
                    out.append("    }")
                    return out

    if mnem in ("shl", "sal", "shr", "sar", "rol", "ror") and len(ops) == 2:
        bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
        lhs = read_op(insn, ops[0])
        rhs = read_op(insn, ops[1], 1)
        if lhs is not None and rhs is not None:
            cmask = 63 if bits == 64 else 31
            wmask = SIZE_TO_MASK.get(ops[0].size, "0xFFFFFFFFFFFFFFFFULL")
            stype = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}.get(ops[0].size, "int64_t")
            out.append("    {")
            out.append(f"        const uint64_t _a = static_cast<uint64_t>({lhs}) & {wmask};")
            out.append(f"        const unsigned _cnt = static_cast<unsigned>(static_cast<uint64_t>({rhs}) & {cmask}U);")
            out.append("        uint64_t _r = _a;")
            out.append("        if (_cnt > 0U) {")
            if mnem in ("shl", "sal"):
                out.append(f"            ctx->cf = (_cnt <= {bits}U) ? static_cast<uint8_t>((_a >> ({bits}U - _cnt)) & 1ULL) : 0;")
                out.append(f"            _r = (_cnt < {bits}U) ? ((_a << _cnt) & {wmask}) : 0ULL;")
                out.append(f"            ctx->zf = (_r == 0) ? 1 : 0; ctx->sf = static_cast<uint8_t>((_r >> ({bits - 1}U)) & 1ULL);")
                out.append(f"            if (_cnt == 1U) ctx->of = static_cast<uint8_t>(((_r >> ({bits - 1}U)) & 1ULL) ^ ctx->cf);")
            elif mnem == "shr":
                out.append(f"            ctx->cf = (_cnt <= {bits}U) ? static_cast<uint8_t>((_a >> (_cnt - 1U)) & 1ULL) : 0;")
                out.append(f"            _r = (_cnt < {bits}U) ? (_a >> _cnt) : 0ULL;")
                out.append(f"            ctx->zf = (_r == 0) ? 1 : 0; ctx->sf = static_cast<uint8_t>((_r >> ({bits - 1}U)) & 1ULL);")
                out.append(f"            if (_cnt == 1U) ctx->of = static_cast<uint8_t>((_a >> ({bits - 1}U)) & 1ULL);")
            elif mnem == "sar":
                out.append(f"            ctx->cf = (_cnt <= {bits}U) ? static_cast<uint8_t>((_a >> (_cnt - 1U)) & 1ULL) : static_cast<uint8_t>((_a >> {bits - 1}U) & 1ULL);")
                out.append(f"            _r = (_cnt < {bits}U) ? (static_cast<uint64_t>(static_cast<{stype}>(_a) >> _cnt) & {wmask}) : (((_a >> {bits - 1}U) & 1ULL) ? {wmask} : 0ULL);")
                out.append(f"            ctx->zf = (_r == 0) ? 1 : 0; ctx->sf = static_cast<uint8_t>((_r >> ({bits - 1}U)) & 1ULL);")
                out.append("            if (_cnt == 1U) ctx->of = 0;")
            elif mnem == "rol":
                out.append(f"            const unsigned _rc = _cnt % {bits}U;")
                out.append(f"            _r = (_rc == 0U) ? _a : (((_a << _rc) | (_a >> ({bits}U - _rc))) & {wmask});")
                out.append("            ctx->cf = static_cast<uint8_t>(_r & 1ULL);")
            elif mnem == "ror":
                out.append(f"            const unsigned _rc = _cnt % {bits}U;")
                out.append(f"            _r = (_rc == 0U) ? _a : (((_a >> _rc) | (_a << ({bits}U - _rc))) & {wmask});")
                out.append(f"            ctx->cf = static_cast<uint8_t>((_r >> ({bits - 1}U)) & 1ULL);")
            out.append("        }")
            dst = write_op(insn, ops[0], "_r")
            if dst is not None:
                out.append(f"        {dst}")
                out.append("    }")
                return out

    if mnem == "imul":
        if len(ops) == 2:
            bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
            stype = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}.get(ops[0].size, "int64_t")
            lhs = read_op(insn, ops[0])
            rhs = read_op(insn, ops[1], ops[0].size)
            if lhs is not None and rhs is not None:
                dst = write_op(insn, ops[0], f"static_cast<{stype}>({lhs}) * static_cast<{stype}>({rhs})")
                if dst is not None:
                    out.append(f"    {dst}")
                    return out
        elif len(ops) == 3:
            stype = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}.get(ops[0].size, "int64_t")
            s1 = read_op(insn, ops[1])
            s2 = read_op(insn, ops[2], ops[0].size)
            if s1 is not None and s2 is not None:
                dst = write_op(insn, ops[0], f"static_cast<{stype}>({s1}) * static_cast<{stype}>({s2})")
                if dst is not None:
                    out.append(f"    {dst}")
                    return out

    if mnem in ("div", "idiv") and len(ops) == 1:
        sz = ops[0].size
        denom = read_op(insn, ops[0])
        if denom is not None:
            if sz == 4:
                if mnem == "div":
                    out.append(f"    {{ const uint64_t _num = (static_cast<uint64_t>(static_cast<uint32_t>(ctx->rdx)) << 32) | static_cast<uint32_t>(ctx->rax); const uint32_t _den = static_cast<uint32_t>({denom}); if (_den) {{ ctx->rax = static_cast<uint32_t>(_num / _den); ctx->rdx = static_cast<uint32_t>(_num % _den); }} }}")
                else:
                    out.append(f"    {{ const int64_t _num = (static_cast<int64_t>(static_cast<int32_t>(ctx->rdx)) << 32) | static_cast<uint32_t>(ctx->rax); const int32_t _den = static_cast<int32_t>({denom}); if (_den) {{ ctx->rax = static_cast<uint32_t>(static_cast<int32_t>(_num / _den)); ctx->rdx = static_cast<uint32_t>(static_cast<int32_t>(_num % _den)); }} }}")
                return out
            elif sz == 8:
                if mnem == "div":
                    out.append(f"    {{ const unsigned __int128 _num = (static_cast<unsigned __int128>(ctx->rdx) << 64) | ctx->rax; const uint64_t _den = static_cast<uint64_t>({denom}); if (_den) {{ ctx->rax = static_cast<uint64_t>(_num / _den); ctx->rdx = static_cast<uint64_t>(_num % _den); }} }}")
                else:
                    out.append(f"    {{ const __int128 _num = (static_cast<__int128>(static_cast<int64_t>(ctx->rdx)) << 64) | ctx->rax; const int64_t _den = static_cast<int64_t>({denom}); if (_den) {{ ctx->rax = static_cast<uint64_t>(static_cast<int64_t>(_num / _den)); ctx->rdx = static_cast<uint64_t>(static_cast<int64_t>(_num % _den)); }} }}")
                return out

    if mnem == "cmp" and len(ops) == 2:
        bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
        lhs = read_op(insn, ops[0])
        rhs = read_op(insn, ops[1], ops[0].size)
        if lhs is not None and rhs is not None:
            out.append("    {")
            out.append(f"        const uint64_t _a = static_cast<uint64_t>({lhs});")
            out.append(f"        const uint64_t _b = static_cast<uint64_t>({rhs});")
            out.append(f"        ctx->update_flags_sub(_a, _b, _a - _b, {bits}U);")
            out.append("    }")
            return out

    if mnem == "test" and len(ops) == 2:
        bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
        lhs = read_op(insn, ops[0])
        rhs = read_op(insn, ops[1], ops[0].size)
        if lhs is not None and rhs is not None:
            out.append(f"    ctx->update_flags_logic(static_cast<uint64_t>({lhs}) & static_cast<uint64_t>({rhs}), {bits}U);")
            return out

    if mnem.startswith("cmov") and mnem[4:] in COND_MAP and len(ops) == 2:
        cond = COND_MAP[mnem[4:]]
        src = read_op(insn, ops[1], ops[0].size)
        dst = write_op(insn, ops[0], src) if src is not None else None
        if dst is not None:
            out.append(f"    if ({cond}) {{ {dst} }}")
            return out

    if mnem.startswith("set") and mnem[3:] in COND_MAP and len(ops) == 1:
        cond = COND_MAP[mnem[3:]]
        dst = write_op(insn, ops[0], f"({cond}) ? 1ULL : 0ULL")
        if dst is not None:
            out.append(f"    {dst}")
            return out

    if mnem == "xchg" and len(ops) == 2:
        a = read_op(insn, ops[0])
        b = read_op(insn, ops[1])
        da = write_op(insn, ops[0], "_xb")
        db = write_op(insn, ops[1], "_xa")
        if a is not None and b is not None and da is not None and db is not None:
            out.append(f"    {{ const uint64_t _xa = static_cast<uint64_t>({a}); const uint64_t _xb = static_cast<uint64_t>({b}); {da} {db} }}")
            return out

    if mnem == "cmpxchg" and len(ops) == 2:
        bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
        wmask = SIZE_TO_MASK.get(ops[0].size, "0xFFFFFFFFFFFFFFFFULL")
        dst_val = read_op(insn, ops[0])
        src_val = read_op(insn, ops[1])
        dst_wr = write_op(insn, ops[0], src_val) if src_val is not None else None
        acc_wr = write_reg({1: "al", 2: "ax", 4: "eax", 8: "rax"}[ops[0].size], "_cur")
        if dst_val is not None and dst_wr is not None and acc_wr is not None:
            out.append("    {")
            out.append(f"        const uint64_t _cur = static_cast<uint64_t>({dst_val}) & {wmask};")
            out.append(f"        const uint64_t _acc = ctx->rax & {wmask};")
            out.append(f"        ctx->update_flags_sub(_acc, _cur, _acc - _cur, {bits}U);")
            out.append(f"        if (_acc == _cur) {{ {dst_wr} }} else {{ {acc_wr} }}")
            out.append("    }")
            return out

    if mnem == "xadd" and len(ops) == 2:
        bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
        lhs = read_op(insn, ops[0])
        rhs = read_op(insn, ops[1])
        d0 = write_op(insn, ops[0], "_r")
        d1 = write_op(insn, ops[1], "_a")
        if lhs is not None and rhs is not None and d0 is not None and d1 is not None:
            out.append(f"    {{ const uint64_t _a = static_cast<uint64_t>({lhs}); const uint64_t _b = static_cast<uint64_t>({rhs}); const uint64_t _r = _a + _b; {d0} {d1} ctx->update_flags_add(_a, _b, _r, {bits}U); }}")
            return out

    if mnem == "bswap" and len(ops) == 1 and ops[0].type == X86_OP_REG:
        val = read_op(insn, ops[0])
        if val is not None:
            expr = f"__builtin_bswap64({val})" if ops[0].size == 8 else f"__builtin_bswap32(static_cast<uint32_t>({val}))"
            dst = write_op(insn, ops[0], expr)
            if dst is not None:
                out.append(f"    {dst}")
                return out

    if mnem in ("bt", "bts", "btr", "btc") and len(ops) == 2:
        bits = (ops[0].size * 8) if ops[0].size in (1, 2, 4, 8) else 64
        lhs = read_op(insn, ops[0])
        rhs = read_op(insn, ops[1], 1)
        if lhs is not None and rhs is not None:
            out.append(f"    {{ const unsigned _bit = static_cast<unsigned>(static_cast<uint64_t>({rhs}) & {bits - 1}U); const uint64_t _v = static_cast<uint64_t>({lhs}); ctx->cf = static_cast<uint8_t>((_v >> _bit) & 1ULL);")
            if mnem == "bts":
                out.append(f"      {write_op(insn, ops[0], '_v | (1ULL << _bit)')}")
            elif mnem == "btr":
                out.append(f"      {write_op(insn, ops[0], '_v & ~(1ULL << _bit)')}")
            elif mnem == "btc":
                out.append(f"      {write_op(insn, ops[0], '_v ^ (1ULL << _bit)')}")
            out.append("    }")
            return out

    if mnem in ("bsf", "bsr") and len(ops) == 2:
        src = read_op(insn, ops[1])
        wmask = SIZE_TO_MASK.get(ops[1].size, "0xFFFFFFFFFFFFFFFFULL")
        if src is not None:
            builtin = "__builtin_ctzll(_v)" if mnem == "bsf" else "63 - __builtin_clzll(_v)"
            dst = write_op(insn, ops[0], builtin)
            if dst is not None:
                out.append(f"    {{ const uint64_t _v = static_cast<uint64_t>({src}) & {wmask}; ctx->zf = (_v == 0) ? 1 : 0; if (_v != 0) {{ {dst} }} }}")
                return out

    if mnem.startswith("rep ") and any(k in mnem for k in ("movs", "stos")):
        sz_char = mnem[-1]
        step = {"b": 1, "w": 2, "d": 4, "q": 8}.get(sz_char, 1)
        ctype = SIZE_TO_CTYPE[step]
        if "stos" in mnem:
            out.append(f"    while (ctx->rcx != 0) {{ outlast::mem_write<{ctype}>(ctx->rdi, static_cast<{ctype}>(ctx->rax)); ctx->rdi += ctx->df ? -{step}ULL : {step}ULL; --ctx->rcx; }}")
            return out
        if "movs" in mnem:
            out.append(f"    while (ctx->rcx != 0) {{ outlast::mem_write<{ctype}>(ctx->rdi, outlast::mem_read<{ctype}>(ctx->rsi)); ctx->rsi += ctx->df ? -{step}ULL : {step}ULL; ctx->rdi += ctx->df ? -{step}ULL : {step}ULL; --ctx->rcx; }}")
            return out

    sse_out = lift_sse(insn, mnem, ops)
    if sse_out is not None:
        out.extend(sse_out)
        return out

    if mnem == "call" and len(ops) == 1:
        ret_va = insn.address + insn.size
        wr_fn = "stack_write" if _FAST_STACK else "mem_write_plain"
        if ops[0].type == X86_OP_IMM:
            target = ops[0].imm & 0xFFFFFFFFFFFFFFFF
            out.append("    ctx->rsp -= 8;")
            out.append(f"    outlast::{wr_fn}<uint64_t>(ctx->rsp, 0x{ret_va:x}ULL);")
            if target in known_funcs:
                out.append(f"    {func_symbol(target)}(ctx);")
            else:
                out.append(f"    outlast::dispatch_indirect_call(0x{target:x}ULL, ctx);")
            return out
        target_expr = read_op(insn, ops[0])
        if target_expr is not None:
            out.append(f"    {{ const uint64_t _target = static_cast<uint64_t>({target_expr}); ctx->rsp -= 8; outlast::{wr_fn}<uint64_t>(ctx->rsp, 0x{ret_va:x}ULL); outlast::dispatch_indirect_call(_target, ctx); }}")
            return out

    if mnem == "jmp" and len(ops) == 1:
        if ops[0].type == X86_OP_IMM:
            target = ops[0].imm & 0xFFFFFFFFFFFFFFFF
            if func_start <= target < func_end and target in local_labels:
                out.append(f"    goto L_{target:016x};")
            elif target in known_funcs:
                out.append(f"    {func_symbol(target)}(ctx);")
                out.append("    return;")
            else:
                out.append(f"    outlast::dispatch_indirect_call(0x{target:x}ULL, ctx);")
                out.append("    return;")
            return out
        target_expr = read_op(insn, ops[0])
        if target_expr is not None:
            out.append(f"    outlast::dispatch_indirect_call(static_cast<uint64_t>({target_expr}), ctx);")
            out.append("    return;")
            return out

    if mnem in JCC_COND_MAP and len(ops) == 1 and ops[0].type == X86_OP_IMM:
        target = ops[0].imm & 0xFFFFFFFFFFFFFFFF
        cond = JCC_COND_MAP[mnem]
        if func_start <= target < func_end and target in local_labels:
            out.append(f"    if ({cond}) goto L_{target:016x};")
            return out
        if target in known_funcs:
            out.append(f"    if ({cond}) {{ {func_symbol(target)}(ctx); return; }}")
            return out
        out.append(f"    if ({cond}) {{ outlast::dispatch_indirect_call(0x{target:x}ULL, ctx); return; }}")
        return out

    if mnem in ("jrcxz", "jecxz", "jcxz", "loop", "loope", "loopz", "loopne", "loopnz") and len(ops) == 1 and ops[0].type == X86_OP_IMM:
        target = ops[0].imm & 0xFFFFFFFFFFFFFFFF
        if func_start <= target < func_end and target in local_labels:
            if mnem == "jrcxz":
                out.append(f"    if (ctx->rcx == 0) goto L_{target:016x};")
            elif mnem == "jecxz":
                out.append(f"    if (static_cast<uint32_t>(ctx->rcx) == 0) goto L_{target:016x};")
            elif mnem == "jcxz":
                out.append(f"    if (static_cast<uint16_t>(ctx->rcx) == 0) goto L_{target:016x};")
            elif mnem == "loop":
                out.append(f"    --ctx->rcx; if (ctx->rcx != 0) goto L_{target:016x};")
            elif mnem in ("loope", "loopz"):
                out.append(f"    --ctx->rcx; if (ctx->rcx != 0 && ctx->zf) goto L_{target:016x};")
            elif mnem in ("loopne", "loopnz"):
                out.append(f"    --ctx->rcx; if (ctx->rcx != 0 && !ctx->zf) goto L_{target:016x};")
            return out

    out.append(f"    /* unlifted @ 0x{insn.address:x}: {mnem} {insn.op_str} */")
    return out


def function_end(va: int, size: int, next_va: Optional[int], pdata_end: int) -> int:
    """Exclusive end of the bytes to disassemble.

    The exported size counts only the addresses in the function body, which can
    have gaps (e.g. unresolved switch cases), so va + size may cut off the tail.
    """
    end = va + size
    if next_va is not None:
        end = max(end, min(next_va, va + size * 2 + 0x400))
    return max(end, pdata_end)


def pointed_to_code(pe: "pefile.PE", known: Set[int]) -> List[int]:
    """16-byte aligned code addresses stored in data (vtables, callback tables).

    Tiny leaf functions reached only through such pointers can be missing from
    the exported symbol list, which makes calls to them silently do nothing.
    """
    base = pe.OPTIONAL_HEADER.ImageBase
    text = next(s for s in pe.sections if s.Name.rstrip(b"\0") == b".text")
    lo = base + text.VirtualAddress
    hi = lo + min(text.Misc_VirtualSize, text.SizeOfRawData)
    found: Set[int] = set()
    for s in pe.sections:
        if s.Name.rstrip(b"\0") not in (b".rdata", b".data"):
            continue
        data = s.get_data()
        for (value,) in struct.iter_unpack("<Q", data[: len(data) & ~7]):
            if lo <= value < hi and value % 16 == 0 and value not in known:
                found.add(value)
    # Targets of direct calls (E8) and tail jumps (E9) that start a function.
    code = text.get_data()[: hi - lo]
    for opcode, before in ((b"\xe8", (0xCC, 0xC3)), (b"\xe9", (0xCC,))):
        pos = code.find(opcode)
        while 0 <= pos <= len(code) - 5:
            off = pos + 5 + struct.unpack_from("<i", code, pos + 1)[0]
            value = lo + off
            if 0 < off < len(code) and value % 16 == 0 and code[off - 1] in before and value not in known:
                found.add(value)
            pos = code.find(opcode, pos + 1)
    # Code addresses taken with `lea reg, [rip + x]` (constructor and callback
    # pointers). The target may also follow a backward `jmp rel32`.
    pos = code.find(b"\x8d", 1)
    while 0 <= pos <= len(code) - 6:
        if code[pos - 1] & 0xF8 == 0x48 and code[pos + 1] & 0xC7 == 0x05:
            off = pos + 6 + struct.unpack_from("<i", code, pos + 2)[0]
            value = lo + off
            if (5 < off < len(code) and value % 16 == 0 and value not in known
                    and (code[off - 1] in (0xCC, 0xC3) or code[off - 5] == 0xE9)):
                found.add(value)
        pos = code.find(b"\x8d", pos + 1)
    return sorted(found)


def leaf_size(md: "Cs", read_va, va: int) -> int:
    """Bytes up to the first ret/jmp that no earlier branch jumps past."""
    furthest = va
    for i in md.disasm(read_va(va, 0x1000), va):
        end = i.address + i.size
        if i.mnemonic.startswith("j") and len(i.operands) == 1 and i.operands[0].type == X86_OP_IMM:
            target = i.operands[0].imm
            if va < target < va + 0x1000 and i.mnemonic != "jmp":
                furthest = max(furthest, target)
        if (i.mnemonic == "jmp" or i.mnemonic.endswith(("ret", "int3"))) and end > furthest:
            return end - va
    return 0


def read_pdata(pe: "pefile.PE", read_va) -> Dict[int, int]:
    """Map function start VA -> end VA from the x64 exception directory."""
    base = pe.OPTIONAL_HEADER.ImageBase
    d = pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
    raw = read_va(base + d.VirtualAddress, d.Size)
    ends: Dict[int, int] = {}
    for off in range(0, len(raw) - 11, 12):
        begin, end, _ = struct.unpack_from("<III", raw, off)
        if begin and end > begin:
            ends[base + begin] = base + end
    return ends


def read_chained_chunks(read_va, base: int, dir_rva: int, dir_size: int) -> Dict[int, List[Tuple[int, int]]]:
    """Map parent function start VA -> [(chunk start, chunk end)] for chained unwind entries.

    The compiler splits big functions into pieces (cold code, shared epilogues) that the
    exception directory links together with UNW_FLAG_CHAININFO. Jumps from the parent into a
    piece must stay inside one lifted function, so the pieces are lifted together with it.
    """
    raw = read_va(base + dir_rva, dir_size)
    entries: Dict[int, Tuple[int, int]] = {}
    for off in range(0, len(raw) - 11, 12):
        begin, end, unwind = struct.unpack_from("<III", raw, off)
        if begin and end > begin:
            entries[begin] = (end, unwind)
    parent_of: Dict[int, int] = {}
    for begin, (_end, unwind) in entries.items():
        if not unwind & 1:
            info = read_va(base + unwind, 4)
            if len(info) < 4 or not (info[0] >> 3) & 4:
                continue
            codes = info[2]
            pr = read_va(base + unwind + 4 + ((codes + 1) & ~1) * 2, 12)
            if len(pr) == 12:
                parent_of[begin] = struct.unpack_from("<I", pr, 0)[0]
    chunks: Dict[int, List[Tuple[int, int]]] = {}
    for begin in parent_of:
        root, hops = begin, 0
        while root in parent_of and hops < 16:
            root = parent_of[root]
            hops += 1
        if root != begin and root in entries:
            chunks.setdefault(base + root, []).append((base + begin, base + entries[begin][0]))
    for lst in chunks.values():
        lst.sort()
    return chunks


def switch_targets(insns, read_va, image_base: int, start: int, end: int) -> List[int]:
    """Targets of MSVC jump tables: dword RVAs read as [base + index*4 + table]."""
    targets: Set[int] = set()
    for i in insns:
        if i.mnemonic != "mov" or len(i.operands) != 2 or i.operands[1].type != X86_OP_MEM:
            continue
        mem = i.operands[1].mem
        if mem.scale != 4 or mem.base == 0 or mem.disp < 0x1000:
            continue
        raw = read_va(image_base + mem.disp, 4 * 4096)
        bad = 0
        for off in range(0, len(raw) - 3, 4):
            target = image_base + struct.unpack_from("<I", raw, off)[0]
            if not start <= target < end:
                # a default/out-of-function case (tail into a chunk) must not end the scan
                bad += 1
                if bad > 4:
                    break
                continue
            bad = 0
            targets.add(target)
    return sorted(targets)


def funclet_resume(md: "Cs", read_va, funclet_va: int, lo: int, hi: int) -> Optional[int]:
    """Resume address a catch funclet returns in rax (`lea rax, [rip + disp]`).

    MSVC ends a catch funclet that continues with such a lea and a ret. A funclet
    that rethrows ends in a call and int3 and has no resume address at all.
    """
    for insn in md.disasm(read_va(funclet_va, 1024), funclet_va):
        if insn.mnemonic in ("ret", "int3", "ud2"):
            return None
        if insn.mnemonic != "lea" or len(insn.operands) != 2:
            continue
        dst, src = insn.operands
        if dst.type != X86_OP_REG or dst.reg != X86_REG_RAX or src.type != X86_OP_MEM:
            continue
        if src.mem.base != X86_REG_RIP:
            continue
        target = insn.address + insn.size + src.mem.disp
        if lo <= target < hi:
            return target
    return None


def read_eh_catches(pe: "pefile.PE", read_va, image_base: int, md: "Cs") -> Dict[int, List[dict]]:
    """Map function start VA -> C++ catch handlers, read from .pdata/.xdata.

    Each entry is {funclet, resume, adjectives, catch_obj_disp, disp_frame,
    try_low, try_high}. Only functions that own a catch appear. Funclet bodies
    are skipped: their .xdata points at the parent FuncInfo, so without that
    filter they look like parents too.
    """
    d = pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
    if not d.Size:
        return {}
    raw = read_va(image_base + d.VirtualAddress, d.Size)
    entries: List[Tuple[int, int, int]] = []
    for off in range(0, len(raw) - 11, 12):
        begin, end, unwind = struct.unpack_from("<III", raw, off)
        if begin and end > begin:
            entries.append((begin, end, unwind))
    ends = {image_base + b: image_base + e for b, e, _ in entries}

    parents: Dict[int, List[dict]] = {}
    funclets: Set[int] = set()
    for begin, _end, unwind in entries:
        info = read_va(image_base + unwind, 4)
        if len(info) < 4:
            continue
        if not (info[0] >> 3) & 3:  # UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER
            continue
        after = image_base + unwind + 4 + ((info[2] + 1) & ~1) * 2
        raw_fi = read_va(after + 4, 4)
        if len(raw_fi) < 4:
            continue
        fi_rva = struct.unpack("<i", raw_fi)[0]
        if fi_rva <= 0:
            continue
        fi = read_va(image_base + fi_rva, 28)
        if len(fi) < 28:
            continue
        magic, _max_state, _disp_unwind, n_try, disp_try, _n_ip, _disp_ip = \
            struct.unpack_from("<IiiIiiI", fi, 0)
        if magic not in (0x19930520, 0x19930521, 0x19930522) or not n_try or disp_try <= 0:
            continue
        catches: List[dict] = []
        for t in range(min(n_try, 64)):
            tb = read_va(image_base + disp_try + t * 20, 20)
            if len(tb) < 20:
                break
            try_low, try_high, _catch_high, n_catch, disp_h = struct.unpack("<iiiIi", tb)
            if n_catch > 64 or disp_h <= 0:
                continue
            for h in range(n_catch):
                ht = read_va(image_base + disp_h + h * 20, 20)
                if len(ht) < 20:
                    break
                adjectives, disp_type, disp_catch_obj, disp_of_handler, disp_frame = \
                    struct.unpack("<Iiiii", ht)
                if disp_of_handler <= 0:
                    continue
                catches.append(dict(funclet=image_base + disp_of_handler, resume=None,
                                    adjectives=adjectives, type=disp_type,
                                    catch_obj_disp=disp_catch_obj, disp_frame=disp_frame,
                                    try_low=try_low, try_high=try_high))
        if catches:
            parents[image_base + begin] = catches
            funclets.update(c["funclet"] for c in catches)

    for funclet in funclets:
        parents.pop(funclet, None)
    for begin, catches in parents.items():
        lo = begin
        hi = ends.get(begin, begin)
        for c in catches:
            c["resume"] = funclet_resume(md, read_va, c["funclet"], lo, hi)
    return parents


def load_overrides() -> Dict[int, int]:
    """Game functions replaced by "return N" (see lifter/overrides.json). Used to skip parts of the
    game that are not needed yet (analytics, ads, ...) until real C++ exception handling and friends exist."""
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "overrides.json")
    if not os.path.exists(path):
        return {}
    with open(path, "r", encoding="utf-8") as f:
        raw = json.load(f)
    return {int(k, 16): int(v.get("rax", 0)) for k, v in raw.items() if not k.startswith("_")}


OVERRIDES: Dict[int, int] = load_overrides()


def load_probes() -> Dict[int, list]:
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "probes.json")
    if not os.path.exists(path):
        return {}
    with open(path, "r", encoding="utf-8") as f:
        raw = json.load(f)
    return {int(k, 16): v for k, v in raw.items() if not k.startswith("_")}


PROBES: Dict[int, list] = load_probes()


_SYNC_MNEMS = {"pause", "mfence", "sfence", "lfence", "cmpxchg", "cmpxchg16b", "xadd"}


def _compute_sync_profile(insns, local_labels, cases) -> Tuple[bool, Set[int]]:
    """Return (is_sync_func, spin_insn_addrs).
    Mirrors project-biohazard-aot's compute_sync_profile: functions with LOCK/atomic/fence/
    pause/XCHG-mem keep ordered TSO accesses; otherwise only tight self-looping spin-wait
    blocks polling memory without stores/calls keep ordered accesses."""
    for ins in insns:
        mnem = ins.mnemonic
        if _has_lock_prefix(ins):
            return True, set()
        if mnem in _SYNC_MNEMS:
            return True, set()
        if mnem == "xchg" and any(op.type == X86_OP_MEM for op in ins.operands):
            return True, set()

    # Detect small self-looping spin-wait blocks (<= 12 insns, backward branch, no store/call).
    spin_addrs: Set[int] = set()
    n = len(insns)
    i = 0
    while i < n:
        # Block starts at index 0, local_labels, or right after a branch/ret.
        blk: List = []
        j = i
        has_store_or_call = False
        is_spin = False
        while j < n:
            ins = insns[j]
            if j != i and ins.address in local_labels:
                break
            blk.append(ins)
            mnem = ins.mnemonic
            if len(blk) > 12 or ins.address in cases:
                has_store_or_call = True
                break
            if mnem in ("call", "ret", "retn", "retf"):
                has_store_or_call = True
                break
            if mnem == "jmp" or mnem in JCC_COND_MAP or mnem.startswith("loop"):
                if len(ins.operands) == 1 and ins.operands[0].type == X86_OP_IMM:
                    t = ins.operands[0].imm & 0xFFFFFFFFFFFFFFFF
                    if blk[0].address <= t <= ins.address:
                        is_spin = True
                j += 1
                break
            if mnem not in ("cmp", "test", "bt") and len(ins.operands) >= 1 and ins.operands[0].type == X86_OP_MEM:
                has_store_or_call = True
            j += 1
        if is_spin and not has_store_or_call:
            for ins in blk:
                spin_addrs.add(ins.address)
        i = max(j, i + 1)
    return False, spin_addrs


_GPR_NAMES = ("rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
              "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15")
_GPR_RE = re.compile(r"\bctx->(" + "|".join(_GPR_NAMES) + r")\b")
_GPR_WRITE_RE = re.compile(r"\bctx->(" + "|".join(_GPR_NAMES) + r")\s*(?:=|\+=|-=|&=|\|=|\^=|\+\+|--)")
_GPR_PRE_INCDEC_RE = re.compile(r"(?:\+\+|--)\s*ctx->(" + "|".join(_GPR_NAMES) + r")\b")
_CALL_LINE_RE = re.compile(
    r"\b(?:sub_[0-9a-f]{16}\s*\(|dispatch_indirect_call\s*\(|outlast::probe\s*\(|outlast_trace_assert_state\s*\(|outlast::eh_unknown_resume\s*\()"
)


def _apply_local_regs(lines: List[str]) -> List[str]:
    """Promote guest GPRs to local uint64_t variables within a function, loading at entry
    and flushing/reloading only at call/return/indirect-dispatch/probe boundaries."""
    used: List[str] = []
    used_set: Set[str] = set()
    written_set: Set[str] = set()
    for l in lines:
        for m in _GPR_RE.finditer(l):
            r = m.group(1)
            if r not in used_set:
                used_set.add(r)
                used.append(r)
        for m in _GPR_WRITE_RE.finditer(l):
            written_set.add(m.group(1))
        for m in _GPR_PRE_INCDEC_RE.finditer(l):
            written_set.add(m.group(1))
    if not used:
        return lines

    written = [r for r in used if r in written_set]
    flush_stmt = " ".join(f"ctx->{r} = _r_{r};" for r in written)
    reload_stmt = " ".join(f"_r_{r} = ctx->{r};" for r in used)
    load_header = [f"    uint64_t _r_{r} = ctx->{r};" for r in used]

    out: List[str] = [lines[0]] + load_header
    for l in lines[1:-1]:
        # Re-read inside rewritten line
        rl = _GPR_RE.sub(r"_r_\1", l)
        s = rl.strip()
        is_call = _CALL_LINE_RE.search(l) is not None
        is_ret = s == "return;"
        is_cond_call = is_call and s.startswith("if (")
        is_block_call = is_call and s.startswith("{ ") and s.endswith(" }")
        is_default_case = is_call and s.startswith("default:")

        if is_ret:
            if flush_stmt:
                out.append(f"    {flush_stmt}")
            out.append(rl)
        elif is_default_case:
            # default: outlast::dispatch_indirect_call(_t, ctx); return;
            rest = s[len("default:"):].strip()
            out.append(f"      default: {{ {flush_stmt} {rest} }}")
        elif is_cond_call:
            # if (cond) { call(ctx); return; }
            m = re.match(r"^(\s*if\s*\(.*\)\s*\{\s*)(.*?)(\s*\}\s*)$", rl)
            if m:
                out.append(f"{m.group(1)}{flush_stmt} {m.group(2)}{m.group(3)}")
            else:
                if flush_stmt:
                    out.append(f"    {flush_stmt}")
                out.append(rl)
                if reload_stmt and "return;" not in s:
                    out.append(f"    {reload_stmt}")
        elif is_block_call:
            # { const uint64_t _target = ...; _r_rsp -= 8; stack_write(...); dispatch_indirect_call(...); }
            # Flush right before the call inside the block, reload right after.
            m = re.search(r"(outlast::(?:dispatch_indirect_call|probe)\([^;]*;\s*|sub_[0-9a-f]{16}\([^;]*;\s*)", rl)
            if m:
                pre = rl[:m.start()]
                call_part = m.group(1)
                post = rl[m.end():]
                after = f"{reload_stmt} " if (reload_stmt and "return;" not in rl) else ""
                out.append(f"{pre}{flush_stmt} {call_part}{after}{post}")
            else:
                if flush_stmt:
                    out.append(f"    {flush_stmt}")
                out.append(rl)
                if reload_stmt and "return;" not in s:
                    out.append(f"    {reload_stmt}")
        elif is_call:
            if flush_stmt:
                out.append(f"    {flush_stmt}")
            out.append(rl)
            if reload_stmt and "return;" not in s:
                out.append(f"    {reload_stmt}")
        else:
            out.append(rl)
    out.append(lines[-1])
    return out


def lift_function(
    md: "Cs",
    code: bytes,
    func_va: int,
    known_funcs: Set[int],
    read_va,
    image_base: int,
    jump_targets: Dict[int, List[int]],
    chunks: Optional[List[Tuple[int, int]]] = None,
    eh_catches: Optional[List[dict]] = None,
) -> str:
    if func_va in OVERRIDES:
        return (f"void {func_symbol(func_va)}(outlast::CPUContext* __restrict ctx) {{\n"
                f"    // override (lifter/overrides.json): function skipped, returns {OVERRIDES[func_va]}\n"
                f"    ctx->rax = {OVERRIDES[func_va]}ULL;\n    ctx->rsp += 8;\n}}")
    insns = list(md.disasm(code, func_va))
    func_end = func_va + len(code)
    func_lo = func_va
    for c_start, c_end in chunks or []:
        c_code = read_va(c_start, c_end - c_start).rstrip(b"\xcc")
        seen = {i.address for i in insns}
        insns.extend(i for i in md.disasm(c_code, c_start) if i.address not in seen)
        func_end = max(func_end, c_start + len(c_code))
        func_lo = min(func_lo, c_start)
    insn_addrs = {i.address for i in insns}

    loop_jcc = {"jrcxz", "jecxz", "jcxz", "loop", "loope", "loopz", "loopne", "loopnz"}
    local_labels: Set[int] = set()
    for i in insns:
        if (i.mnemonic == "jmp" or i.mnemonic in JCC_COND_MAP or i.mnemonic in loop_jcc) and len(i.operands) == 1:
            if i.operands[0].type == X86_OP_IMM:
                t = i.operands[0].imm & 0xFFFFFFFFFFFFFFFF
                if t in insn_addrs:
                    local_labels.add(t)

    # Indirect jumps that stay inside this function (switch statements).
    cases: Dict[int, List[int]] = {}
    indirect = [i for i in insns
                if i.mnemonic == "jmp" and len(i.operands) == 1 and i.operands[0].type != X86_OP_IMM]
    if indirect:
        scanned = switch_targets(insns, read_va, image_base, func_lo, func_end)
        for i in indirect:
            found = set(scanned) | set(jump_targets.get(i.address, []))
            inside = sorted(t for t in found if t in insn_addrs)
            if inside:
                cases[i.address] = inside
                local_labels.update(inside)

    # --eh: the catch continuation addresses a funclet can resume at must be labels.
    eh = eh_catches or []
    resume_labels: List[int] = []
    for c in eh:
        r = c.get("resume")
        if r is not None and r in insn_addrs and r not in resume_labels:
            resume_labels.append(r)
            local_labels.add(r)

    lines = [f"void {func_symbol(func_va)}(outlast::CPUContext* __restrict ctx) {{"]
    if eh:
        lines.append("    uint64_t _eh_resume = 0;")
        lines.append("    for (;;) {")
        lines.append("    try {")
        lines.append("    if (_eh_resume != 0) {  // came back from a catch funclet")
        lines.append("        const uint64_t _eh_r = _eh_resume;")
        lines.append("        _eh_resume = 0;")
        lines.append("        switch (_eh_r) {")
        for r in resume_labels:
            lines.append(f"        case 0x{r:x}ULL: goto L_{r:016x};")
        lines.append("        default: break;")
        lines.append("        }")
        lines.append("        outlast::eh_unknown_resume(_eh_r, ctx);")
        lines.append("        return;")
        lines.append("    }")
    flag_modes = _compute_flag_modes(insns, local_labels, cases)
    if _FAST_TSO:
        is_sync_func, spin_addrs = _compute_sync_profile(insns, local_labels, cases)
    else:
        is_sync_func, spin_addrs = True, set()
    global _CUR_INSN_PLAIN_MEM
    for _idx, i in enumerate(insns):
        _CUR_INSN_PLAIN_MEM = (not is_sync_func) and (i.address not in spin_addrs)
        if i.address in cases:
            expr = read_op(i, i.operands[0])
            if expr is not None:
                if i.address in local_labels:
                    lines.append(f"L_{i.address:016x}:")
                lines.append(f"    {{ const uint64_t _t = static_cast<uint64_t>({expr});")
                lines.append("      switch (_t) {")
                lines.extend(f"      case 0x{t:x}ULL: goto L_{t:016x};" for t in cases[i.address])
                lines.append("      default: outlast::dispatch_indirect_call(_t, ctx); return;")
                lines.append("      } }")
                continue
        lifted = lift_instruction(i, func_lo, func_end, known_funcs, local_labels)
        if _FAST_FLAGS:
            lifted = _apply_flag_mode(lifted, flag_modes[_idx])
        if _has_lock_prefix(i) and i.mnemonic not in ("jmp", "call", "ret"):
            # LOCK prefix: serialise through one global spinlock (labels stay outside the lock)
            lbl = [l for l in lifted if l.endswith(":") and l.startswith("L_")]
            rest = [l for l in lifted if l not in lbl]
            if not any("goto " in l or "return" in l for l in rest):
                lifted = lbl + ["    outlast::x86_lock_acquire();"] + rest + ["    outlast::x86_lock_release();"]
        if i.address in PROBES:
            adds = ", ".join(f"ctx->{r} + {int(o)}ULL" for r, o in PROBES[i.address])
            probe = [f"    if (outlast::probe_hit(0x{i.address:x}ULL)) outlast::probe(0x{i.address:x}ULL, ctx, {{{adds}}});"]
            k = 0
            while k < len(lifted) and lifted[k].startswith("L_") and lifted[k].endswith(":"):
                k += 1
            lifted = lifted[:k] + probe + lifted[k:]
        lines.extend(lifted)
    _CUR_INSN_PLAIN_MEM = False
    if eh:
        cond = " || ".join(f"(_eh_e.catch_funclet_va == 0x{c['funclet']:x}ULL)" for c in eh)
        lines.append("    } catch (outlast::GuestException& _eh_e) {")
        lines.append(f"        if (!({cond})) throw;  // not this function's catch")
        lines.append("        _eh_resume = outlast::eh_run_catch(_eh_e, ctx);")
        lines.append("        if (_eh_resume == 0) return;")
        lines.append("        continue;")
        lines.append("    }")
        lines.append("    return;")
        lines.append("    }")
    lines.append("}")
    if _LOCAL_REGS and not eh:
        lines = _apply_local_regs(lines)
    return "\n".join(lines)


_FLAG_OVERWRITE_ALL = {
    "add", "sub", "cmp", "test", "and", "or", "xor", "neg",
    "adc", "sbb",
}
_FLAG_READ_PARITY = {
    "jp", "jnp", "jpe", "jpo",
    "setp", "setnp", "setpe", "setpo",
    "cmovp", "cmovnp", "cmovpe", "cmovpo",
    "lahf", "pushf", "pushfq", "pushfd",
}
_FLAG_UPDATE_RE = re.compile(r"ctx->update_flags_(add|sub|logic|inc|dec|adc|sbb)\(")


def _compute_flag_modes(insns, local_labels, cases) -> List[str]:
    """Conservative backward liveness pass: returns 'none', 'nopf', or 'full' per insn."""
    n = len(insns)
    modes = ["full"] * n
    flags_live = True
    pf_live = True
    for idx in range(n - 1, -1, -1):
        ins = insns[idx]
        mnem = ins.mnemonic
        if ins.address in cases:
            flags_live = True
            pf_live = True
            modes[idx] = "full"
            continue
        if mnem in ("call", "ret", "retn", "retf"):
            # Win64 ABI defines RFLAGS status flags as volatile across calls/returns.
            flags_live = False
            pf_live = False
            modes[idx] = "none"
        elif mnem == "jmp" or mnem.startswith("loop") or (mnem.startswith("j") and mnem != "jmp"):
            flags_live = True
            pf_live = True
            modes[idx] = "full"
        else:
            if not flags_live:
                modes[idx] = "none"
            elif not pf_live:
                modes[idx] = "nopf"
            else:
                modes[idx] = "full"
            if mnem in _FLAG_OVERWRITE_ALL:
                flags_live = False
                pf_live = False
            if mnem in ("adc", "sbb", "rcl", "rcr") or mnem.startswith(("cmov", "set")):
                flags_live = True
            if mnem in _FLAG_READ_PARITY:
                flags_live = True
                pf_live = True
            if mnem in ("cmc", "adcx", "adox") or mnem.startswith("fcmov"):
                flags_live = True  # these read CF (and OF) without being in the lists above
        if ins.address in local_labels:
            flags_live = True
            pf_live = True
    return modes


def _apply_flag_mode(lines: List[str], mode: str) -> List[str]:
    if mode == "full":
        return lines
    out: List[str] = []
    for l in lines:
        if _FLAG_UPDATE_RE.search(l):
            # repe/repne scas/cmps update ZF and then read it in the same loop line to decide when to
            # stop, so that update must never be dropped (only its parity part may be).
            reads_flags_itself = re.search(r"ctx->(zf|cf|sf|of|pf)\b", l) is not None
            # Only a STANDALONE update statement may be deleted. Compound lines (e.g. xadd emits
            # "{ ... store ...; ctx->update_flags_add(...); }" on one line) also do real work such as
            # the memory write, so deleting them removed 75 of 175 lock xadd instructions (refcount
            # corruption -> boot crash). For those only the parity part may be dropped.
            standalone = re.fullmatch(r"\s*ctx->update_flags_\w+\([^;]*\);\s*", l) is not None
            if mode == "none" and not reads_flags_itself and standalone:
                continue
            if "ctx->pf" in l:
                out.append(l)
                continue
            l = _FLAG_UPDATE_RE.sub(r"ctx->update_flags_\1_nopf(", l)
        out.append(l)
    return out


def build_va_reader(pe: "pefile.PE"):
    image_base = pe.OPTIONAL_HEADER.ImageBase
    sections = [
        (image_base + s.VirtualAddress, s.Misc_VirtualSize, s.get_data())
        for s in pe.sections
    ]

    def read_va(va: int, size: int) -> bytes:
        for sec_va, sec_vsize, sec_data in sections:
            if sec_va <= va < sec_va + sec_vsize:
                off = va - sec_va
                return sec_data[off : off + size]
        return b""

    return read_va


def write_func_table_init(path: str, parsed_funcs: List[Tuple[int, int]], include_header: str) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    chunk_size = 2000
    with open(path, "w", encoding="utf-8") as inf:
        inf.write(f'#include "{include_header}"\n\n')
        for va, _ in parsed_funcs:
            inf.write(f"void {func_symbol(va)}(outlast::CPUContext* ctx);\n")
        inf.write("\nnamespace outlast {\nnamespace {\n")
        num_chunks = (len(parsed_funcs) + chunk_size - 1) // chunk_size
        for c_idx in range(num_chunks):
            batch = parsed_funcs[c_idx * chunk_size : (c_idx + 1) * chunk_size]
            inf.write(f"void register_chunk_{c_idx}() {{\n")
            for va, _ in batch:
                inf.write(f"    register_lifted_func(0x{va:x}ULL, &{func_symbol(va)});\n")
            inf.write("}\n")
        inf.write("}  // namespace\n\nvoid register_all_lifted_functions() {\n")
        for c_idx in range(num_chunks):
            inf.write(f"    register_chunk_{c_idx}();\n")
        inf.write("}\n}  // namespace outlast\n")


def report_unlifted(out_dir: str) -> None:
    """Count instructions the lifter could not translate (they become comments = silent wrong code)."""
    import collections
    import glob
    import re as _re

    pat = _re.compile(r"/\* unlifted @ 0x[0-9a-f]+: (\S+)")
    counts: "collections.Counter[str]" = collections.Counter()
    for path in glob.glob(os.path.join(out_dir, "*.cpp")):
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                m = pat.search(line)
                if m:
                    counts[m.group(1)] += 1
    total = sum(counts.values())
    lines = [f"UNLIFTED instructions total={total} distinct={len(counts)}"]
    lines += [f"  {n:8d}  {mn}" for mn, n in counts.most_common(80)]
    text = "\n".join(lines)
    print(text)
    with open(os.path.join(out_dir, "unlifted_report.txt"), "w", encoding="utf-8") as fh:
        fh.write(text + "\n")


def run_lifter(
    pe_path: str,
    symbols_path: str,
    out_dir: str,
    shard_size: int,
    max_functions: Optional[int],
    runtime_init_path: str,
    eh: bool = False,
) -> None:
    if pefile is None or Cs is None:
        raise RuntimeError("pefile and capstone packages are required to run pe_lifter.py")

    with open(symbols_path, "r", encoding="utf-8") as f:
        symbols = json.load(f)

    pe = pefile.PE(pe_path, fast_load=True)
    read_va = build_va_reader(pe)
    collect_ro_ranges(pe)
    if _FAST_RODATA:
        print(f"OUTLAST_FAST_RODATA=1: {len(_RO_RANGES)} read-only section ranges")

    raw_funcs = symbols.get("functions", [])
    parsed_funcs: List[Tuple[int, int]] = []
    for entry in raw_funcs:
        va = int(entry["address"], 16)
        size = int(entry.get("size", 0))
        if size > 0:
            parsed_funcs.append((va, size))
    parsed_funcs.sort(key=lambda x: x[0])

    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True

    # Add functions that are only reachable through pointers. They get an exact
    # size and must not be stretched towards the next function below.
    listed = {va for va, _ in parsed_funcs}
    added = {va: leaf_size(md, read_va, va) for va in pointed_to_code(pe, listed)}
    added = {va: size for va, size in added.items() if size > 0}
    parsed_funcs = sorted(parsed_funcs + list(added.items()))
    print(f"Added {len(added)} unlisted functions missing from the symbol list")

    if max_functions is not None:
        parsed_funcs = parsed_funcs[:max_functions]

    image_base = pe.OPTIONAL_HEADER.ImageBase
    exc_dir = pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
    chunk_map = read_chained_chunks(read_va, image_base, exc_dir.VirtualAddress, exc_dir.Size)
    chunk_starts = {c for lst in chunk_map.values() for c, _ in lst}
    parsed_funcs = [(va, sz) for va, sz in parsed_funcs if va not in chunk_starts]
    print(f"Merged {len(chunk_starts)} chained unwind chunks into {len(chunk_map)} parent functions")

    # --eh: find the functions that own a C++ catch. Off = no change to the output.
    eh_catches: Dict[int, List[dict]] = {}
    if eh:
        eh_catches = read_eh_catches(pe, read_va, image_base, md)
        present = {va for va, _ in parsed_funcs}
        missing: Dict[int, int] = {}
        for catches in eh_catches.values():
            for c in catches:
                f = c["funclet"]
                if f not in present and f not in missing:
                    size = leaf_size(md, read_va, f)
                    if size > 0:
                        missing[f] = size
        if missing:
            added.update(missing)
            parsed_funcs = sorted(parsed_funcs + list(missing.items()))
            print(f"Added {len(missing)} catch funclets missing from the symbol list")
        have_resume = sum(1 for cs in eh_catches.values() for c in cs if c["resume"] is not None)
        print(f"--eh: {len(eh_catches)} functions with a catch funclet, {have_resume} continue")

    known_funcs: Set[int] = {va for va, _ in parsed_funcs}
    os.makedirs(out_dir, exist_ok=True)

    pdata_ends = read_pdata(pe, read_va)
    jump_targets = {
        int(t["address"], 16): [int(x, 16) for x in t.get("targets", [])]
        for t in symbols.get("jump_tables", [])
    }
    starts = [v for v, _ in parsed_funcs if v not in added]
    next_starts = dict(zip(starts, starts[1:]))

    decls_path = os.path.join(out_dir, "lifted_decls.h")
    with open(decls_path, "w", encoding="utf-8") as df:
        df.write("#pragma once\n#include \"../../runtime/cpu_context.h\"\n\n")
        for va, _ in parsed_funcs:
            df.write(f"__attribute__((visibility(\"hidden\"))) void {func_symbol(va)}(outlast::CPUContext* ctx);\n")

    shard_count = 0
    for start in range(0, len(parsed_funcs), shard_size):
        batch = parsed_funcs[start : start + shard_size]
        shard_path = os.path.join(out_dir, f"shard_{shard_count:04d}.cpp")
        with open(shard_path, "w", encoding="utf-8") as sf:
            sf.write('#include "lifted_decls.h"\n')
            if eh:
                sf.write('#include "../../runtime/guest_exception.h"\n')
            sf.write("\n")
            for va, size in batch:
                if va in added:
                    end = va + size
                else:
                    end = function_end(va, size, next_starts.get(va), pdata_ends.get(va, 0))
                code = read_va(va, end - va).rstrip(b"\xcc")
                sf.write(lift_function(md, code, va, known_funcs, read_va, image_base, jump_targets, chunk_map.get(va), eh_catches.get(va)))
                sf.write("\n\n")
        shard_count += 1

    init_path = os.path.join(out_dir, "func_table_init.cpp")
    write_func_table_init(init_path, parsed_funcs, "lifted_decls.h")
    if runtime_init_path:
        write_func_table_init(runtime_init_path, parsed_funcs, "cpu_context.h")

    print(f"Lifted {len(parsed_funcs)} functions into {shard_count} shards in {out_dir}")
    report_unlifted(out_dir)


def main() -> None:
    parser = argparse.ArgumentParser(description="Lift OLGame.exe x86_64 functions to sharded C++20.")
    parser.add_argument("--pe", default="binaries/OLGame.exe")
    parser.add_argument("--symbols", default="build/olgame_symbols.json")
    parser.add_argument("--out-dir", default="lifter/out")
    parser.add_argument("--runtime-init", default="runtime/func_table_init.cpp")
    parser.add_argument("--shard-size", type=int, default=200)
    parser.add_argument("--max-functions", type=int, default=None)
    parser.add_argument("--eh", action="store_true",
                        help="wrap functions with a C++ catch funclet in a host try/catch "
                             "(needs -DOUTLAST_GUEST_EH=1 in the runtime build; see STUBS.md)")
    args = parser.parse_args()
    run_lifter(args.pe, args.symbols, args.out_dir, args.shard_size, args.max_functions,
               args.runtime_init, args.eh)


if __name__ == "__main__":
    main()
