#!/usr/bin/env python3
"""
Generate RISC-V instruction database for Osiris.
Parses riscv-opcodes format directly to compute encodings.
"""

import base64
import os
import re
from pathlib import Path

OPCODES_DIR = Path(__file__).parent / "riscv-opcodes" / "extensions"

# Standard RISC-V register field positions
FIELD_RD = (11, 7)      # bits 11..7
FIELD_RS1 = (19, 15)    # bits 19..15
FIELD_RS2 = (24, 20)    # bits 24..20
FIELD_RS3 = (31, 27)    # bits 31..27 (for R4-type)

# Fixed register values (following Osiris paper - one variant per opcode)
REG_RD = 10   # a0
REG_RS1 = 11  # a1
REG_RS2 = 12  # a2
REG_RS3 = 13  # a3

# FP registers
FREG_RD = 10   # fa0
FREG_RS1 = 11  # fa1
FREG_RS2 = 0   # ft0
FREG_RS3 = 1   # ft1

# Instructions to skip (cause control flow issues or are privileged)
SKIP_INSTRUCTIONS = {
    'jal', 'jalr', 'beq', 'bne', 'blt', 'bge', 'bltu', 'bgeu',
    'ret', 'jr', 'j', 'call', 'tail',
    'beqz', 'bnez', 'bltz', 'bgtz', 'blez', 'bgez',
    'bgt', 'ble', 'bgtu', 'bleu',
    'ecall',  # system call - will cause issues
    'mret', 'sret', 'uret', 'mnret',  # return from trap
    'wfi',  # wait for interrupt - will hang
    'sfence.vma', 'hfence.vvma', 'hfence.gvma',  # privileged
    'sinval.vma', 'sfence.w.inval', 'sfence.inval.ir',  # privileged
    'hinval.vvma', 'hinval.gvma',  # hypervisor
    'hlv.b', 'hlv.bu', 'hlv.h', 'hlv.hu', 'hlv.w', 'hlv.wu', 'hlv.d',  # hypervisor
    'hsv.b', 'hsv.h', 'hsv.w', 'hsv.d',  # hypervisor
    'hlvx.hu', 'hlvx.wu',  # hypervisor
    'dret',  # debug return
    'c.j', 'c.jr', 'c.jalr', 'c.jal',  # compressed jumps
    'c.beqz', 'c.bnez',  # compressed branches
    'c.ebreak',  # compressed ebreak
    'cm.jt', 'cm.jalt',  # table jump
}

# Operand field mappings - which bits each operand occupies
OPERAND_FIELDS = {
    'rd': (11, 7),
    'rs1': (19, 15),
    'rs2': (24, 20),
    'rs3': (31, 27),
    'fd': (11, 7),      # FP destination
    'fs1': (19, 15),    # FP source 1
    'fs2': (24, 20),    # FP source 2
    'fs3': (31, 27),    # FP source 3
    'rm': (14, 12),     # rounding mode
    'aq': (26, 26),     # acquire
    'rl': (25, 25),     # release
    'fm': (31, 28),     # fence mode
    'pred': (27, 24),   # fence predecessor
    'succ': (23, 20),   # fence successor
    'shamtw': (24, 20), # shift amount (32-bit)
    'shamtd': (25, 20), # shift amount (64-bit)
    'shamt': (25, 20),  # shift amount
}


def parse_bit_range(spec):
    """Parse bit range like '31..25' or single bit like '26'."""
    if '..' in spec:
        hi, lo = spec.split('..')
        return int(hi), int(lo)
    else:
        bit = int(spec)
        return bit, bit


def parse_value(val_str):
    """Parse value, handling hex (0x...), binary (0b...), and decimal."""
    val_str = val_str.strip()
    if val_str.startswith('0x') or val_str.startswith('0X'):
        return int(val_str, 16)
    elif val_str.startswith('0b') or val_str.startswith('0B'):
        return int(val_str, 2)
    return int(val_str)


def set_bits(encoding, hi, lo, value):
    """Set bits hi..lo in encoding to value."""
    width = hi - lo + 1
    mask = (1 << width) - 1
    value = value & mask  # truncate to field width
    encoding |= (value << lo)
    return encoding


def parse_instruction_line(line):
    """Parse an instruction definition line from riscv-opcodes.

    Returns (instr_name, operands, fixed_bits) or None if not a valid instruction.
    """
    line = line.strip()

    # Skip empty lines, comments, pseudo-ops
    if not line or line.startswith('#') or line.startswith('$'):
        return None

    # Split into tokens
    parts = line.split()
    if len(parts) < 2:
        return None

    instr_name = parts[0]

    # Parse remaining tokens into operands and fixed bit fields
    operands = []
    fixed_bits = []  # list of (hi, lo, value)

    for token in parts[1:]:
        if '=' in token:
            # Fixed bit field: "31..25=32" or "14..12=0" or "6..2=0x0C"
            field, value = token.split('=')
            hi, lo = parse_bit_range(field)
            val = parse_value(value)
            fixed_bits.append((hi, lo, val))
        else:
            # Operand name
            operands.append(token)

    return instr_name, operands, fixed_bits


def compute_encoding(operands, fixed_bits, is_fp=False):
    """Compute the instruction encoding with fixed register values."""
    encoding = 0

    # Apply fixed bit fields
    for hi, lo, val in fixed_bits:
        encoding = set_bits(encoding, hi, lo, val)

    # Apply register values for operands
    for op in operands:
        if op in ('rd',):
            encoding = set_bits(encoding, 11, 7, REG_RD if not is_fp else REG_RD)
        elif op in ('rs1',):
            encoding = set_bits(encoding, 19, 15, REG_RS1)
        elif op in ('rs2',):
            encoding = set_bits(encoding, 24, 20, REG_RS2)
        elif op in ('rs3',):
            encoding = set_bits(encoding, 31, 27, REG_RS3)
        elif op in ('fd',):
            encoding = set_bits(encoding, 11, 7, FREG_RD)
        elif op in ('fs1',):
            encoding = set_bits(encoding, 19, 15, FREG_RS1)
        elif op in ('fs2',):
            encoding = set_bits(encoding, 24, 20, FREG_RS2)
        elif op in ('fs3',):
            encoding = set_bits(encoding, 31, 27, FREG_RS3)
        elif op in ('rm',):
            # Rounding mode - use RNE (round to nearest, ties to even)
            encoding = set_bits(encoding, 14, 12, 0)
        elif op in ('aq',):
            encoding = set_bits(encoding, 26, 26, 0)
        elif op in ('rl',):
            encoding = set_bits(encoding, 25, 25, 0)
        elif op in ('fm',):
            encoding = set_bits(encoding, 31, 28, 0)
        elif op in ('pred',):
            encoding = set_bits(encoding, 27, 24, 0xF)  # iorw
        elif op in ('succ',):
            encoding = set_bits(encoding, 23, 20, 0xF)  # iorw
        elif op in ('shamtw',):
            encoding = set_bits(encoding, 24, 20, 1)  # shift by 1
        elif op in ('shamtd', 'shamt'):
            encoding = set_bits(encoding, 25, 20, 1)  # shift by 1
        elif op.startswith('imm') or op.startswith('bimm') or op.startswith('jimm'):
            # Immediate fields - set to 0 (or small offset for loads/stores)
            pass
        elif op in ('csr',):
            # CSR address - use cycle (0xC00)
            encoding = set_bits(encoding, 31, 20, 0xC00)
        elif op in ('zimm',):
            # CSR immediate - use 0
            pass
        # Ignore other operands (we'll set them to 0 by default)

    return encoding


def encoding_to_bytes(encoding, size=4):
    """Convert encoding integer to little-endian bytes."""
    return encoding.to_bytes(size, byteorder='little')


def generate_asm_string(instr_name, operands, is_fp=False):
    """Generate assembly string for display."""
    reg_rd = 'fa0' if is_fp and instr_name.startswith('f') else 'a0'
    reg_rs1 = 'fa1' if is_fp and any(op in ('fs1',) for op in operands) else 'a1'
    reg_rs2 = 'ft0' if is_fp and any(op in ('fs2',) for op in operands) else 'a2'

    # Determine operands for display
    asm_operands = []
    for op in operands:
        if op == 'rd':
            asm_operands.append('a0')
        elif op == 'fd':
            asm_operands.append('fa0')
        elif op == 'rs1':
            asm_operands.append('a1')
        elif op == 'fs1':
            asm_operands.append('fa1')
        elif op == 'rs2':
            asm_operands.append('a2')
        elif op == 'fs2':
            asm_operands.append('ft0')
        elif op == 'rs3':
            asm_operands.append('a3')
        elif op == 'fs3':
            asm_operands.append('ft1')
        elif op.startswith('imm12') and 'rs1' in operands:
            # Load/store format: 0(a1)
            asm_operands.append('0(a1)')
        elif op.startswith('imm'):
            asm_operands.append('0')
        elif op.startswith('shamt'):
            asm_operands.append('1')
        elif op == 'csr':
            asm_operands.append('cycle')
        elif op == 'zimm':
            asm_operands.append('0')
        # Skip other internal fields

    if asm_operands:
        return f"{instr_name} {', '.join(asm_operands)}"
    return instr_name


def is_fp_instruction(instr_name, operands):
    """Check if this is a floating-point instruction."""
    return any(op in ('fd', 'fs1', 'fs2', 'fs3') for op in operands)


def get_instruction_size(instr_name, operands, fixed_bits):
    """Determine instruction size (2 for compressed, 4 for normal)."""
    # Check opcode field for compressed instructions (bits 1..0 != 3)
    for hi, lo, val in fixed_bits:
        if lo == 0 and hi <= 1:
            if val != 3:
                return 2  # Compressed instruction
    return 4


def process_extension_file(filepath):
    """Process one extension file and return list of (bytecode, asm, category, extension, isa_set)."""
    results = []
    ext_name = filepath.stem  # e.g., 'rv_i', 'rv_zbb'

    # Map extension name to category
    extension = ext_name.upper().replace('_', '-')

    with open(filepath, 'r') as f:
        for line in f:
            parsed = parse_instruction_line(line)
            if not parsed:
                continue

            instr_name, operands, fixed_bits = parsed

            # Skip problematic instructions
            if instr_name in SKIP_INSTRUCTIONS:
                continue

            # Skip if no fixed bits (probably malformed)
            if not fixed_bits:
                continue

            is_fp = is_fp_instruction(instr_name, operands)

            try:
                encoding = compute_encoding(operands, fixed_bits, is_fp)
                size = get_instruction_size(instr_name, operands, fixed_bits)
                bytecode = encoding_to_bytes(encoding, size)
                b64 = base64.b64encode(bytecode).decode('ascii')

                asm = generate_asm_string(instr_name, operands, is_fp)

                # Determine category
                if 'load' in instr_name or instr_name.startswith('l') and instr_name[1] in 'bhwd':
                    category = 'LOAD'
                elif 'store' in instr_name or instr_name.startswith('s') and instr_name[1] in 'bhwd':
                    category = 'STORE'
                elif instr_name.startswith('amo') or instr_name.startswith('lr') or instr_name.startswith('sc'):
                    category = 'ATOMIC'
                elif instr_name.startswith('f'):
                    category = 'FP'
                elif 'mul' in instr_name or 'div' in instr_name or 'rem' in instr_name:
                    category = 'MULDIV'
                elif 'cbo' in instr_name or 'cache' in instr_name:
                    category = 'CACHE'
                elif 'fence' in instr_name:
                    category = 'FENCE'
                elif 'csr' in instr_name:
                    category = 'CSR'
                else:
                    category = 'ARITH'

                isa_set = extension.split('-')[0]  # RV, RV64, etc.

                results.append((b64, asm, category, extension, isa_set))
            except Exception as e:
                # Skip instructions we can't encode
                pass

    return results


def main():
    all_results = []

    # Only skip compressed instructions (16-bit, need special encoding)
    skip_extensions = {
        'rv_c', 'rv_c_d', 'rv_c_zicfiss', 'rv_c_zihintntl',
        'rv_zcb', 'rv_zcmop', 'rv_zcmp', 'rv_zcmt',
        'rv32_c', 'rv32_c_f', 'rv64_c', 'rv64_zcb',
        'rv32_zclsd', 'rv32_zilsd',  # compressed load/store
    }

    # Process ALL extension files (rv_*, rv32_*, rv64_*)
    for pattern in ['rv_*', 'rv32_*', 'rv64_*']:
        for ext_file in sorted(OPCODES_DIR.glob(pattern)):
            if ext_file.is_file() and ext_file.stem not in skip_extensions:
                results = process_extension_file(ext_file)
                all_results.extend(results)

    # Add C910 custom cache instructions (raw encodings from T-Head manual)
    c910_instructions = [
        # Format: (encoding, asm, category)
        # dcache.civa rs1 - clean and invalidate by VA (rs1=a1=11)
        (0x0278800b, 'dcache.civa a1', 'CACHE'),
        # dcache.iva rs1 - invalidate by VA
        (0x0268800b, 'dcache.iva a1', 'CACHE'),
        # dcache.cva rs1 - clean by VA (writeback)
        (0x0258800b, 'dcache.cva a1', 'CACHE'),
        # dcache.ciall - clean and invalidate all
        (0x0030000b, 'dcache.ciall', 'CACHE'),
        # dcache.iall - invalidate all
        (0x0020000b, 'dcache.iall', 'CACHE'),
        # dcache.call - clean all (writeback)
        (0x0010000b, 'dcache.call', 'CACHE'),
        # icache.iva rs1 - invalidate I-cache by VA
        (0x0308800b, 'icache.iva a1', 'CACHE'),
        # icache.iall - invalidate all I-cache
        (0x0100000b, 'icache.iall', 'CACHE'),
        # sync - full memory barrier
        (0x0180000b, 'sync', 'SYNC'),
        # sync.i - instruction sync
        (0x01a0000b, 'sync.i', 'SYNC'),
        # sync.s - store sync broadcast
        (0x0190000b, 'sync.s', 'SYNC'),
    ]

    for encoding, asm, category in c910_instructions:
        bytecode = encoding.to_bytes(4, byteorder='little')
        b64 = base64.b64encode(bytecode).decode('ascii')
        all_results.append((b64, asm, category, 'THEAD-C910', 'CUSTOM'))

    # Output header
    print("byte_representation;assembly_code;category;extension;isa_set")

    # Output unique instructions (dedup by encoding)
    seen = set()
    for b64, asm, category, extension, isa_set in all_results:
        if b64 not in seen:
            seen.add(b64)
            print(f"{b64};{asm};{category};{extension};{isa_set}")

    # Add synthetic entries (for sleep patterns)
    print(";busy-sleep;SLEEP;SYNTHETIC;SLEEP")
    print(";short-busy-sleep;SLEEP;SYNTHETIC;SLEEP")


if __name__ == '__main__':
    main()
