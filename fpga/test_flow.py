#!/usr/bin/env python3
"""Checks what fpga/Makefile reruns, with stand-ins for the FPGA tools.

    test_flow.py WORKDIR

Yosys, nextpnr and ecppack are replaced by this script, which only writes the
files the real tools would and logs each call, so the make rules can be
checked in seconds. The stand-in nextpnr behaves like the real one on a missed
constraint: it writes its outputs first and exits with 1 afterwards, unless
--timing-allow-fail is given. Checked:

  - a design that misses timing never becomes a bitstream, however often make
    is run, and does once it meets timing;
  - a seed sweep reruns when NEXTPNR_FLAGS changes, and only then.
"""

import json
import os
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def stand_in(tool, args):
    """Acts as one of the FPGA tools."""
    def value(option):
        return Path(args[args.index(option) + 1])

    if tool == "yosys":
        script = args[args.index("-p") + 1].split()
        Path(script[script.index("-json") + 1].rstrip(";")).write_text("{}\n")
    elif tool == "nextpnr":
        with open(os.environ["FLOW_CALLS"], "a") as f:
            f.write(" ".join(args) + "\n")
        met = os.environ["FLOW_TIMING"] == "met"
        report = {"fmax": {"clk": {"achieved": 50.0 if met else 30.0, "constraint": 40.0}}, "utilization": {}}
        value("--report").write_text(json.dumps(report))
        if "--textcfg" in args:
            value("--textcfg").write_text("config\n")
        return 0 if met or "--timing-allow-fail" in args else 1
    elif tool == "ecppack":
        value("--bit").write_text("bitstream\n")
    return 0


class Flow:
    """The Makefile with its own build directory and the stand-in tools."""

    def __init__(self, workdir):
        self.build = workdir / f"flow-{os.getpid()}-{time.time_ns()}"
        self.build.mkdir(parents=True)
        self.calls_log = self.build / "calls"
        self.bit = self.build / "fpga" / "pulse_hello.bit"

    def make(self, *args, timing="met"):
        """Runs make; returns (exit code, nextpnr calls so far)."""
        # GNU make 3.81 (macOS) compares times in whole seconds.
        time.sleep(1.1)
        tools = [f"{var}={sys.executable} {Path(__file__).resolve()} --as {tool}" for var, tool in
                 (("YOSYS", "yosys"), ("NEXTPNR", "nextpnr"), ("ECPPACK", "ecppack"))]
        env = {k: v for k, v in os.environ.items()
               if k not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "GITHUB_STEP_SUMMARY")}
        env.update(FLOW_CALLS=str(self.calls_log), FLOW_TIMING=timing)
        r = subprocess.run(["make", "-C", str(HERE), f"BUILD_DIR={self.build}", *tools, *args],
                           env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.output = r.stdout
        calls = len(self.calls_log.read_text().splitlines()) if self.calls_log.exists() else 0
        return r.returncode, calls


def main():
    workdir = Path(sys.argv[1]).resolve()
    failed = 0

    def check(what, ok, flow):
        nonlocal failed
        print(f"{'PASS' if ok else 'FAIL'} {what}")
        if not ok:
            failed += 1
            print("  last make output:\n    " + "\n    ".join(flow.output.splitlines()[-8:]))

    flow = Flow(workdir)
    code, calls = flow.make(timing="missed")
    check("a missed constraint fails the build", code != 0 and calls == 1 and not flow.bit.exists(), flow)
    code, calls = flow.make(timing="missed")
    check("running make again fails too, without a bitstream",
          code != 0 and calls == 2 and not flow.bit.exists(), flow)
    code, calls = flow.make(timing="met")
    check("a design that meets timing gets its bitstream", code == 0 and calls == 3 and flow.bit.exists(), flow)
    code, calls = flow.make()
    check("an unchanged design is not rebuilt", code == 0 and calls == 3, flow)

    flow = Flow(workdir)
    seeds = ("seeds", "SEEDS=1 2")
    for what, args, want in (("a sweep runs every seed", (), 2),
                             ("an unchanged sweep reruns nothing", (), 2),
                             ("new NEXTPNR_FLAGS rerun every seed", ("NEXTPNR_FLAGS=--router router2",), 4),
                             ("SEED, which a sweep ignores, reruns nothing",
                              ("NEXTPNR_FLAGS=--router router2", "SEED=5"), 4)):
        code, calls = flow.make(*seeds, *args)
        check(f"seeds: {what}", code == 0 and calls == want, flow)

    print(f"FPGA build rules: {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    if sys.argv[1] == "--as":
        sys.exit(stand_in(sys.argv[2], sys.argv[3:]))
    sys.exit(main())
