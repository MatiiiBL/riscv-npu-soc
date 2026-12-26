#!/usr/bin/env python3
"""Checks that soc_sim and the ISS accept and reject the same inputs.

    sim_cli.py GOOD.elf UART.elf WORKDIR SIM...

Spec 7.1 gives both simulators a common command line (--max-cycles with a
decimal number, --commit-log, --quiet, one program) and one set of exit
codes: usage and ELF-load errors exit with 125, -h/--help with 0. Only that
common part is checked here; each simulator's own options (its table in
spec 7.1) are not. From a good ELF this crafts malformed ones (wrong type or
machine, missing or truncated program headers, segments outside IMEM/DMEM,
a 4 GiB p_memsz) and runs each case, plus bad command lines, on every
simulator given. A case passes when every simulator returns the expected
exit code. Each run gets a 1 GiB
address-space limit where the OS enforces one (Linux), so a loader that
allocates p_memsz bytes before checking the segment aborts instead of
exiting with 125. tools/elf2hex.py must refuse the same ELF files.

Output that cannot be written must not look like a passing run either: a
file-size limit stands in for a full disk while the commit log of GOOD.elf
or the stdout of UART.elf (a passing program that prints) is written, and
every simulator must exit with 125. Exits nonzero if any case fails.
"""

import resource
import signal
import struct
import subprocess
import sys
from pathlib import Path

TIME_LIMIT = 10  # seconds per run; a good ELF here finishes in well under 1
MEMORY_LIMIT = 1 << 30
USAGE_ERROR = 125
ELF2HEX = Path(__file__).resolve().parents[2] / "tools" / "elf2hex.py"


def load_headers(data):
    """Offsets of the PT_LOAD program headers of an ELF32 image."""
    (phoff,) = struct.unpack_from("<I", data, 28)
    phentsize, phnum = struct.unpack_from("<HH", data, 42)
    offsets = [phoff + i * phentsize for i in range(phnum)]
    return [off for off in offsets if struct.unpack_from("<I", data, off)[0] == 1]


def patched(data, *fields):
    """A copy of `data` with each (offset, struct format, value) written in."""
    out = bytearray(data)
    for offset, fmt, value in fields:
        struct.pack_into(fmt, out, offset, value)
    return out


def elf_cases(good):
    """(name, image, expected exit code) for the crafted ELF files."""
    first = load_headers(good)[0]
    return [
        ("good", good, 0),
        ("not ELF", b"\x7fELG" + good[4:], USAGE_ERROR),
        ("too short", good[:40], USAGE_ERROR),
        ("ELF64 class", patched(good, (4, "<B", 2)), USAGE_ERROR),
        ("big-endian", patched(good, (5, "<B", 2)), USAGE_ERROR),
        ("e_type ET_REL", patched(good, (16, "<H", 1)), USAGE_ERROR),
        ("e_type ET_DYN", patched(good, (16, "<H", 3)), USAGE_ERROR),
        ("e_machine x86", patched(good, (18, "<H", 3)), USAGE_ERROR),
        ("no program headers", patched(good, (42, "<H", 0), (44, "<H", 0)), USAGE_ERROR),
        ("short phentsize", patched(good, (42, "<H", 16)), USAGE_ERROR),
        ("program headers past EOF", patched(good, (28, "<I", len(good) - 8)), USAGE_ERROR),
        ("p_memsz 4 GiB", patched(good, (first + 20, "<I", 0xFFFFFFF0)), USAGE_ERROR),
        ("p_filesz > p_memsz", patched(good, (first + 16, "<I", 0x100000)), USAGE_ERROR),
        ("p_offset past EOF", patched(good, (first + 4, "<I", len(good) + 4)), USAGE_ERROR),
        ("segment in MMIO", patched(good, (first + 12, "<I", 0x20000000)), USAGE_ERROR),
        ("segment crossing IMEM end", patched(good, (first + 12, "<I", 0xFFF0)), USAGE_ERROR),
        ("segment crossing DMEM end", patched(good, (first + 12, "<I", 0x1003FFF0)), USAGE_ERROR),
    ]


def cli_cases(elf):
    """(name, arguments, expected exit code) for command lines."""
    return [
        ("-h", ["-h"], 0),
        ("--help", ["--help"], 0),
        ("--max-cycles 100", ["--max-cycles", "100", elf], 124),
        ("--max-cycles -1", ["--max-cycles", "-1", elf], USAGE_ERROR),
        ("--max-cycles 0x10", ["--max-cycles", "0x10", elf], USAGE_ERROR),
        ("--max-cycles 1e3", ["--max-cycles", "1e3", elf], USAGE_ERROR),
        ("--max-cycles empty", ["--max-cycles", "", elf], USAGE_ERROR),
        ("--max-cycles too big", ["--max-cycles", "18446744073709551616", elf], USAGE_ERROR),
        ("--max-cycles missing", [elf, "--max-cycles"], USAGE_ERROR),
        ("--commit-log missing", [elf, "--commit-log"], USAGE_ERROR),
        ("--commit-log unwritable", ["--commit-log", "/nonexistent/log", elf], USAGE_ERROR),
        ("unknown option", ["--bogus", elf], USAGE_ERROR),
        ("two programs", [elf, elf], USAGE_ERROR),
        ("no program", [], USAGE_ERROR),
        ("missing file", ["/nonexistent/program.elf"], USAGE_ERROR),
    ]


def limit_memory():
    try:
        resource.setrlimit(resource.RLIMIT_AS, (MEMORY_LIMIT, MEMORY_LIMIT))
    except (ValueError, OSError):
        pass  # not supported here (macOS); the exit codes are still checked


def run(sim, args):
    try:
        r = subprocess.run([sim, "--quiet", *args], capture_output=True, timeout=TIME_LIMIT,
                           preexec_fn=limit_memory)
        return r.returncode
    except subprocess.TimeoutExpired:
        return "timeout"


def run_disk_full(sim, args, stdout_path, limit):
    """Runs with stdout in a file and every file capped at `limit` bytes. With
    SIGXFSZ ignored, a write past the cap fails with EFBIG, as one on a full
    disk fails with ENOSPC."""
    def cap_files():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (limit, limit))

    with open(stdout_path, "wb") as out:
        try:
            r = subprocess.run([sim, "--quiet", *args], stdout=out, stderr=subprocess.DEVNULL,
                               timeout=TIME_LIMIT, preexec_fn=cap_files)
            return r.returncode
        except subprocess.TimeoutExpired:
            return "timeout"


def main():
    good_path, uart_path = Path(sys.argv[1]), Path(sys.argv[2])
    workdir, sims = Path(sys.argv[3]), sys.argv[4:]
    workdir.mkdir(parents=True, exist_ok=True)
    good = good_path.read_bytes()

    runs = []
    for i, (name, image, want) in enumerate(elf_cases(good)):
        path = workdir / f"case{i}.elf"
        path.write_bytes(bytes(image))
        runs.append((f"ELF: {name}", [str(path)], want))
    runs += [(f"CLI: {name}", args, want) for name, args, want in cli_cases(str(good_path))]

    results = [(name, want, {Path(sim).name: run(sim, args) for sim in sims}) for name, args, want in runs]

    log, out = str(workdir / "capped.log"), workdir / "capped.out"
    for name, args, limit, want in [
        ("commit log fits", ["--commit-log", log, str(good_path)], 1 << 20, 0),
        ("commit log cut short", ["--commit-log", log, str(good_path)], 1024, USAGE_ERROR),
        ("stdout fits", [str(uart_path)], 1 << 20, 0),
        ("stdout cut short", [str(uart_path)], 1, USAGE_ERROR),
    ]:
        results.append((f"disk full: {name}", want,
                        {Path(sim).name: run_disk_full(sim, args, out, limit) for sim in sims}))

    # elf2hex.py loads the FPGA's memories, so it must refuse the same files.
    for name, args, want in runs:
        if name.startswith("ELF: "):
            r = subprocess.run([sys.executable, str(ELF2HEX), *args, "--imem", str(workdir / "imem.hex")],
                               capture_output=True, timeout=TIME_LIMIT)
            results.append((f"elf2hex, {name}", "an error" if want else "an image",
                            {"elf2hex": "an error" if r.returncode else "an image"}))

    # The ISS has no clock and no --vcd.
    waves = workdir / "waves.vcd"
    waves.write_bytes(b"")
    for sim in (s for s in sims if Path(s).name.startswith("soc_sim")):
        code = run(sim, ["--vcd", str(waves), str(good_path)])
        results.append(("--vcd", "0 and a waveform",
                        {Path(sim).name: "0 and a waveform" if code == 0 and waves.stat().st_size else code}))
        results.append(("--vcd unwritable", USAGE_ERROR,
                        {Path(sim).name: run(sim, ["--vcd", "/nonexistent/waves.vcd", str(good_path)])}))

    failed = 0
    for name, want, got in results:
        if any(code != want for code in got.values()):
            failed += 1
            print(f"FAIL {name}: expected {want}, got {got}")
    print(f"simulator command line, ELF and output checks: {len(results) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
