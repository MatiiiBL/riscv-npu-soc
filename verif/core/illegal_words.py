#!/usr/bin/env python3
"""Checks that every class of reserved instruction encoding halts the core.

    illegal_words.py HALT_ILLEGAL.elf WORKDIR ISS SIM...

halt_illegal.S executes one reserved word and then stores to UART_TX and
SIM_EXIT. This script writes a copy of that program for each word below, with
the word patched in, and runs it on the ISS and on every simulator given. A
decoder that accepts the word goes on to print or to exit with another code,
so a word passes when every run exits with 3 (illegal instruction), prints
nothing, and leaves the same commit log as the ISS. Exits nonzero if any word
fails.
"""

import filecmp
import struct
import subprocess
import sys
from pathlib import Path

PLACEHOLDER = 0x02009093  # the reserved word in halt_illegal.S
ILLEGAL_EXIT = 3
MAX_CYCLES = 10_000  # a jump that is wrongly accepted may loop

LOAD, MISC_MEM, OP_IMM, STORE = 0x03, 0x0F, 0x13, 0x23
OP, BRANCH, JALR, SYSTEM = 0x33, 0x63, 0x67, 0x73
# Major opcodes the core implements; AUIPC, LUI and JAL have no reserved bits.
USED_OPCODES = {LOAD, MISC_MEM, OP_IMM, 0x17, STORE, OP, 0x37, BRANCH, JALR, 0x6F, SYSTEM}


def insn(opcode, funct3=0, funct7=0, rd=0, rs1=0, rs2=0):
    return funct7 << 25 | rs2 << 20 | rs1 << 15 | funct3 << 12 | rd << 7 | opcode


def reserved_words():
    """{word: description} for RV32IM_Zicsr (docs/spec.md section 2)."""
    words = {0x00000000: "all zeros", 0xFFFFFFFF: "all ones"}

    def add(name, word):
        words.setdefault(word, name)

    for low in (0b00, 0b01, 0b10):
        add(f"16-bit encoding, low bits {low:02b}", 0x4500 | low)
    for opcode in range(0x03, 0x80, 4):
        if opcode not in USED_OPCODES:
            add(f"unused opcode 0x{opcode:02x}", insn(opcode))
    for name, opcode, funct3s in (("LOAD", LOAD, (3, 6, 7)), ("STORE", STORE, range(3, 8)),
                                  ("BRANCH", BRANCH, (2, 3)), ("JALR", JALR, range(1, 8)),
                                  ("MISC-MEM", MISC_MEM, range(2, 8)), ("SYSTEM", SYSTEM, (4,))):
        for funct3 in funct3s:
            add(f"{name} funct3 {funct3}", insn(opcode, funct3))
    # funct7: each bit on its own, and SUB/SRA's and MUL's combined.
    funct7s = [1 << bit for bit in range(7)] + [0x21]
    for funct7 in funct7s:
        add(f"SLLI funct7 0x{funct7:02x}", insn(OP_IMM, 1, funct7, rd=1, rs1=1))
        if funct7 != 0x20:
            add(f"SRLI/SRAI funct7 0x{funct7:02x}", insn(OP_IMM, 5, funct7, rd=1, rs1=1))
        for funct3 in range(8):
            if funct7 != 0x01 and (funct7, funct3) not in ((0x20, 0), (0x20, 5)):
                add(f"OP funct7 0x{funct7:02x} funct3 {funct3}", insn(OP, funct3, funct7, 1, 1, 1))
    for name, word in (("SRET", 0x10200073), ("MRET", 0x30200073), ("WFI", 0x10500073),
                       ("SFENCE.VMA", 0x12000073), ("ECALL with rd", 0x000000F3),
                       ("ECALL with rs1", 0x00008073), ("EBREAK with rd", 0x001000F3)):
        add(name, word)
    return words


def run(sim, elf, log):
    r = subprocess.run([sim, "--quiet", "--max-cycles", str(MAX_CYCLES), "--commit-log", log, elf],
                       capture_output=True, timeout=30)
    return r.returncode, r.stdout


def main():
    base = Path(sys.argv[1]).read_bytes()
    workdir, iss, sims = Path(sys.argv[2]), sys.argv[3], sys.argv[4:]
    workdir.mkdir(parents=True, exist_ok=True)
    placeholder = struct.pack("<I", PLACEHOLDER)
    if base.count(placeholder) != 1:
        sys.exit(f"illegal_words: {sys.argv[1]} does not hold 0x{PLACEHOLDER:08x} exactly once")

    words = reserved_words()
    failed = 0
    for word, name in words.items():
        elf = workdir / "word.elf"
        elf.write_bytes(base.replace(placeholder, struct.pack("<I", word)))
        logs = [workdir / f"{Path(sim).name}.commit" for sim in (iss, *sims)]
        problems = []
        for sim, log in zip((iss, *sims), logs):
            code, stdout = run(sim, elf, log)
            if code != ILLEGAL_EXIT:
                problems.append(f"{Path(sim).name} exits with {code}")
            elif stdout:
                problems.append(f"{Path(sim).name} prints {stdout!r}")
            elif not filecmp.cmp(logs[0], log, shallow=False):
                problems.append(f"{Path(sim).name} retires other instructions than the ISS")
        if problems:
            failed += 1
            print(f"FAIL 0x{word:08x} ({name}): {', '.join(problems)}")
    print(f"reserved encodings on {', '.join(Path(s).name for s in (iss, *sims))}: "
          f"{len(words) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
