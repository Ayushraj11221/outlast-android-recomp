#!/usr/bin/env python3
"""Static x86_64 PE -> sharded C++20 lifter for OLGame.exe using pefile + Capstone."""

from __future__ import annotations

import argparse
import json
import os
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

SIZE_TO_CTYPE: Dict[int, str] = {
    1: "uint8_t",
    2: "uint16_t",
    4: "uint32_t",
    8: "uint64_t",
}

JCC_COND_MAP: Dict[str, str] = {
    "je": "ctx->zf",
    "jz": "ctx->zf",
    "jne": "!ctx->zf",
    "jnz": "!ctx->zf",
    "jb": "ctx->cf",
    "jc": "ctx->cf",
    "jae": "!ctx->cf",
    "jnc": "!ctx->cf",
    "jbe": "(ctx->cf || ctx->zf)",
    "ja": "(!ctx->cf && !ctx->zf)",
    "js": "ctx->sf",
    "jns": "!ctx->sf",
    "jo": "ctx->of",
    "jno": "!ctx->of",
    "jl": "(ctx->sf != ctx->of)",
    "jge": "(ctx->sf == ctx->of)",
    "jle": "(ctx->zf || (ctx->sf != ctx->of))",
    "jg": "(!ctx->zf && (ctx->sf == ctx->of))",
}


def func_symbol(va: int) -> str:
    return f"sub_{va:016x}"


def read_reg(reg_name: str) -> Optional[Tuple[str, int]]:
    if reg_name in REG64_MAP:
        return f"ctx->{REG64_MAP[reg_name]}", 8
    if reg_name in REG32_MAP:
        return f"static_cast<uint32_t>(ctx->{REG32_MAP[reg_name]})", 4
    if reg_name in REG16_MAP:
        return f"static_cast<uint16_t>(ctx->{REG16_MAP[reg_name]})", 2
    if reg_name in REG8L_MAP:
        return f"static_cast<uint8_t>(ctx->{REG8L_MAP[reg_name]})", 1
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
    return None


def format_mem_ea(insn, op) -> str:
    parts: List[str] = []
    mem = op.mem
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
        parts.append(f"({idx_expr} * {mem.scale}ULL)" if mem.scale != 1 else idx_expr)
    if mem.disp != 0:
        if mem.disp < 0:
            parts.append(f"(-0x{-mem.disp:x}LL)")
        else:
            parts.append(f"0x{mem.disp:x}ULL")
    return " + ".join(parts) if parts else "0ULL"


def read_op(insn, op) -> Optional[str]:
    if op.type == X86_OP_REG:
        r = read_reg(insn.reg_name(op.reg))
        return r[0] if r else None
    if op.type == X86_OP_IMM:
        val = op.imm & 0xFFFFFFFFFFFFFFFF
        return f"0x{val:x}ULL"
    if op.type == X86_OP_MEM:
        ctype = SIZE_TO_CTYPE.get(op.size, "uint64_t")
        ea = format_mem_ea(insn, op)
        return f"outlast::mem_read<{ctype}>({ea})"
    return None


def write_op(insn, op, expr: str) -> Optional[str]:
    if op.type == X86_OP_REG:
        return write_reg(insn.reg_name(op.reg), expr)
    if op.type == X86_OP_MEM:
        ctype = SIZE_TO_CTYPE.get(op.size, "uint64_t")
        ea = format_mem_ea(insn, op)
        return f"outlast::mem_write<{ctype}>({ea}, static_cast<{ctype}>({expr}));"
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

    if mnem in ("nop", "int3", "endbr64"):
        return out

    if mnem == "ret":
        out.append("    ctx->rsp += 8;")
        out.append("    return;")
        return out

    if mnem == "push" and len(ops) == 1:
        val = read_op(insn, ops[0])
        if val is not None:
            out.append("    ctx->rsp -= 8;")
            out.append(f"    outlast::mem_write<uint64_t>(ctx->rsp, static_cast<uint64_t>({val}));")
            return out

    if mnem == "pop" and len(ops) == 1:
        dst = write_op(insn, ops[0], "outlast::mem_read<uint64_t>(ctx->rsp)")
        if dst is not None:
            out.append(f"    {dst}")
            out.append("    ctx->rsp += 8;")
            return out

    if mnem == "mov" and len(ops) == 2:
        src = read_op(insn, ops[1])
        dst = write_op(insn, ops[0], src) if src is not None else None
        if dst is not None:
            out.append(f"    {dst}")
            return out

    if mnem == "lea" and len(ops) == 2 and ops[1].type == X86_OP_MEM:
        ea = format_mem_ea(insn, ops[1])
        dst = write_op(insn, ops[0], ea)
        if dst is not None:
            out.append(f"    {dst}")
            return out

    if mnem in ("xor", "and", "or", "add", "sub") and len(ops) == 2:
        lhs = read_op(insn, ops[0])
        rhs = read_op(insn, ops[1])
        if lhs is not None and rhs is not None:
            op_sym = {"xor": "^", "and": "&", "or": "|", "add": "+", "sub": "-"}[mnem]
            if mnem == "xor" and ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg == ops[1].reg:
                dst = write_op(insn, ops[0], "0ULL")
                if dst is not None:
                    out.append(f"    {dst}")
                    out.append("    ctx->update_flags_logic64(0ULL);")
                    return out
            out.append("    {")
            out.append(f"        const uint64_t _a = static_cast<uint64_t>({lhs});")
            out.append(f"        const uint64_t _b = static_cast<uint64_t>({rhs});")
            out.append(f"        const uint64_t _r = _a {op_sym} _b;")
            dst = write_op(insn, ops[0], "_r")
            if dst is not None:
                out.append(f"        {dst}")
                if mnem == "add":
                    out.append("        ctx->update_flags_add64(_a, _b, _r);")
                elif mnem == "sub":
                    out.append("        ctx->update_flags_sub64(_a, _b, _r);")
                else:
                    out.append("        ctx->update_flags_logic64(_r);")
                out.append("    }")
                return out

    if mnem == "cmp" and len(ops) == 2:
        lhs = read_op(insn, ops[0])
        rhs = read_op(insn, ops[1])
        if lhs is not None and rhs is not None:
            out.append("    {")
            out.append(f"        const uint64_t _a = static_cast<uint64_t>({lhs});")
            out.append(f"        const uint64_t _b = static_cast<uint64_t>({rhs});")
            out.append("        ctx->update_flags_sub64(_a, _b, _a - _b);")
            out.append("    }")
            return out

    if mnem == "test" and len(ops) == 2:
        lhs = read_op(insn, ops[0])
        rhs = read_op(insn, ops[1])
        if lhs is not None and rhs is not None:
            out.append(f"    ctx->update_flags_logic64(static_cast<uint64_t>({lhs}) & static_cast<uint64_t>({rhs}));")
            return out

    if mnem == "call" and len(ops) == 1:
        if ops[0].type == X86_OP_IMM:
            target = ops[0].imm & 0xFFFFFFFFFFFFFFFF
            if target in known_funcs:
                out.append(f"    {func_symbol(target)}(ctx);")
            else:
                out.append(f"    outlast::dispatch_indirect_call(0x{target:x}ULL, ctx);")
            return out
        target_expr = read_op(insn, ops[0])
        if target_expr is not None:
            out.append(f"    outlast::dispatch_indirect_call(static_cast<uint64_t>({target_expr}), ctx);")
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

    out.append(f"    /* unlifted @ 0x{insn.address:x}: {mnem} {insn.op_str} */")
    return out


def lift_function(
    md: "Cs",
    code: bytes,
    func_va: int,
    known_funcs: Set[int],
) -> str:
    insns = list(md.disasm(code, func_va))
    func_end = func_va + len(code)
    insn_addrs = {i.address for i in insns}

    local_labels: Set[int] = set()
    for i in insns:
        if (i.mnemonic == "jmp" or i.mnemonic in JCC_COND_MAP) and len(i.operands) == 1:
            if i.operands[0].type == X86_OP_IMM:
                t = i.operands[0].imm & 0xFFFFFFFFFFFFFFFF
                if t in insn_addrs:
                    local_labels.add(t)

    lines = [f"void {func_symbol(func_va)}(outlast::CPUContext* ctx) {{"]
    for i in insns:
        lines.extend(lift_instruction(i, func_va, func_end, known_funcs, local_labels))
    lines.append("}")
    return "\n".join(lines)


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


def run_lifter(
    pe_path: str,
    symbols_path: str,
    out_dir: str,
    shard_size: int,
    max_functions: Optional[int],
    runtime_init_path: str,
) -> None:
    if pefile is None or Cs is None:
        raise RuntimeError("pefile and capstone packages are required to run pe_lifter.py")

    with open(symbols_path, "r", encoding="utf-8") as f:
        symbols = json.load(f)

    pe = pefile.PE(pe_path, fast_load=True)
    read_va = build_va_reader(pe)

    raw_funcs = symbols.get("functions", [])
    parsed_funcs: List[Tuple[int, int]] = []
    for entry in raw_funcs:
        va = int(entry["address"], 16)
        size = int(entry.get("size", 0))
        if size > 0:
            parsed_funcs.append((va, size))
    parsed_funcs.sort(key=lambda x: x[0])

    if max_functions is not None:
        parsed_funcs = parsed_funcs[:max_functions]

    known_funcs: Set[int] = {va for va, _ in parsed_funcs}
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True

    os.makedirs(out_dir, exist_ok=True)

    decls_path = os.path.join(out_dir, "lifted_decls.h")
    with open(decls_path, "w", encoding="utf-8") as df:
        df.write("#pragma once\n#include \"../../runtime/cpu_context.h\"\n\n")
        for va, _ in parsed_funcs:
            df.write(f"void {func_symbol(va)}(outlast::CPUContext* ctx);\n")

    shard_count = 0
    for start in range(0, len(parsed_funcs), shard_size):
        batch = parsed_funcs[start : start + shard_size]
        shard_path = os.path.join(out_dir, f"shard_{shard_count:04d}.cpp")
        with open(shard_path, "w", encoding="utf-8") as sf:
            sf.write('#include "lifted_decls.h"\n\n')
            for va, size in batch:
                code = read_va(va, size)
                sf.write(lift_function(md, code, va, known_funcs))
                sf.write("\n\n")
        shard_count += 1

    init_path = os.path.join(out_dir, "func_table_init.cpp")
    write_func_table_init(init_path, parsed_funcs, "lifted_decls.h")
    if runtime_init_path:
        write_func_table_init(runtime_init_path, parsed_funcs, "cpu_context.h")

    print(f"Lifted {len(parsed_funcs)} functions into {shard_count} shards in {out_dir}")


def main() -> None:
    parser = argparse.ArgumentParser(description="Lift OLGame.exe x86_64 functions to sharded C++20.")
    parser.add_argument("--pe", default="binaries/OLGame.exe")
    parser.add_argument("--symbols", default="build/olgame_symbols.json")
    parser.add_argument("--out-dir", default="lifter/out")
    parser.add_argument("--runtime-init", default="runtime/func_table_init.cpp")
    parser.add_argument("--shard-size", type=int, default=200)
    parser.add_argument("--max-functions", type=int, default=None)
    args = parser.parse_args()
    run_lifter(args.pe, args.symbols, args.out_dir, args.shard_size, args.max_functions, args.runtime_init)


if __name__ == "__main__":
    main()
