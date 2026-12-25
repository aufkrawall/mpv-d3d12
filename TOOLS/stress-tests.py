#!/usr/bin/env python3
"""Run the automated tests while every processor is kept busy.

    python TOOLS/stress-tests.py [--rounds 3] [--load 2] [--unit | --acceptance]

The result of a test must not depend on what else the machine is doing. This starts
more busy processes than there are processors, runs the unit tests and the WARP
acceptance matrix several times, and lists everything that did not pass each time.
Nothing may fail. Builds mpv and the tests first, so it needs the toolchain shell
(TOOLS/dev-shell.ps1). The machine is hardly usable meanwhile.
"""

from __future__ import annotations

import argparse
from collections import Counter
import concurrent.futures
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

REPO = Path(__file__).resolve().parents[1]

# Ends together with this script, however that ends: the pipe is closed then.
BUSY = """
import os, sys, threading
def wait():
    sys.stdin.buffer.read()
    os._exit(0)
threading.Thread(target=wait, daemon=True).start()
while True:
    pass
"""


class Load:
    def __init__(self, processes: int) -> None:
        self.count = processes

    def __enter__(self) -> "Load":
        self.processes = [
            subprocess.Popen([sys.executable, "-c", BUSY], stdin=subprocess.PIPE)
            for _ in range(self.count)]
        return self

    def __exit__(self, *_: object) -> None:
        for process in self.processes:
            process.stdin.close()
        for process in self.processes:
            try:
                process.wait(timeout=30)
            except subprocess.TimeoutExpired:
                process.kill()


def build_everything(build: Path) -> bool:
    """The tests run without a rebuild, and must not use outdated programs."""
    spec = importlib.util.spec_from_file_location(
        "build_release", REPO / "build-release.py")
    release = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(release)
    if build == REPO / "build":
        release.prepare_libxml2_runtest()
    return subprocess.run(
        ["ninja", "-C", str(build), "--quiet", "mpv.exe", "mpv.com",
         "meson-test-prereq", *release.subproject_test_targets()]).returncode == 0


def unit_failures(build: Path, log: Path) -> list[str]:
    with log.open("w", encoding="utf-8") as stream:
        code = subprocess.run(
            ["meson", "test", "-C", str(build), "--no-rebuild", "-t", "30"],
            stdout=stream, stderr=subprocess.STDOUT).returncode
    text = log.read_text(encoding="utf-8", errors="replace")
    failures = [f"unit test {name} ({result})" for name, result in re.findall(
        r"^\s*\d+/\d+\s+(\S.*?)\s+(FAIL|ERROR|TIMEOUT)\s", text, re.MULTILINE)]
    if code and not failures:
        failures.append(f"meson test exited with {code}, see {log}")
    return failures


def acceptance_failures(build: Path, output: Path, log: Path) -> list[str]:
    output.unlink(missing_ok=True)
    with log.open("w", encoding="utf-8") as stream:
        code = subprocess.run(
            [sys.executable, str(REPO / "TOOLS" / "d3d12-acceptance.py"),
             "--mpv", str(build / "mpv.com"), "--mode", "warp", "--extended",
             "--output", str(output)],
            stdout=stream, stderr=subprocess.STDOUT).returncode
    if not output.is_file():
        return [f"the acceptance run exited with {code}, see {log}"]
    report = json.loads(output.read_text(encoding="utf-8"))
    failures = [f"acceptance case {case['name']}"
                for case in report["functional_cases"] if not case["passed"]]
    if not report["passed"] and not failures:
        failures.append(f"acceptance setup, see {log}")
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--load", type=float, default=2.0,
                        help="busy processes for each logical processor")
    parser.add_argument("--build", type=Path, default=REPO / "build")
    only = parser.add_mutually_exclusive_group()
    only.add_argument("--unit", action="store_true", help="only the unit tests")
    only.add_argument("--acceptance", action="store_true",
                      help="only the acceptance matrix")
    args = parser.parse_args()

    build = args.build.resolve()
    if not build_everything(build):
        print("the build failed")
        return 1
    logs = build / "stress-logs"
    logs.mkdir(parents=True, exist_ok=True)
    totals: Counter[str] = Counter()
    with Load(round(args.load * (os.cpu_count() or 1))) as load:
        print(f"{load.count} busy processes on {os.cpu_count()} processors",
              flush=True)
        for number in range(1, args.rounds + 1):
            started = time.monotonic()
            # Both at the same time: takes less time, and is even more load.
            with concurrent.futures.ThreadPoolExecutor() as pool:
                runs = []
                if not args.acceptance:
                    runs.append(pool.submit(unit_failures, build,
                                            logs / f"unit-{number}.log"))
                if not args.unit:
                    runs.append(pool.submit(
                        acceptance_failures, build,
                        logs / f"acceptance-{number}.json",
                        logs / f"acceptance-{number}.log"))
                failures = [name for run in runs for name in run.result()]
            totals.update(failures)
            print(f"round {number}/{args.rounds}: {len(failures)} failure(s) in "
                  f"{time.monotonic() - started:.0f} s", flush=True)
            # A test that needed no processor time proves nothing.
            if any(process.poll() is not None for process in load.processes):
                print("the load did not last until the end")
                return 1
    for name, count in totals.most_common():
        print(f"FAILED {count}/{args.rounds} {name}")
    print("nothing depends on the load" if not totals else
          f"{len(totals)} unreliable or broken test(s)")
    return 1 if totals else 0


if __name__ == "__main__":
    sys.exit(main())
