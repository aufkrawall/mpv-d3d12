#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

"""Check that the documented defaults of the fork's options match the binary.

`DOCS/man/options.rst` must state the compiled-in default; the shipped
`mpv.conf` value belongs in `DOCS/d3d12.md`. The compiled defaults themselves
are guarded by `VANILLA_DEFAULT_EXPECTED` in the acceptance harness, which is
the single source of truth this test compares against.

Prose cannot be parsed exactly, so an option whose documented default cannot be
read is skipped. The test fails when a parsed claim contradicts the manifest,
and when it stops finding claims at all - otherwise a global rewording would
turn the check into a no-op that always passes.
"""

from pathlib import Path
import re
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[1]
OPTIONS = ROOT / "DOCS" / "man" / "options.rst"
harness = runpy.run_path(str(ROOT / "TOOLS" / "d3d12-acceptance.py"))
EXPECTED = harness["VANILLA_DEFAULT_EXPECTED"]

# Options this fork adds; vanilla options stay documented by upstream, so a
# disagreement there is not this fork's business.
FORK_OPTIONS = {
    "d3d12-adapter", "d3d12-warp", "d3d12-feature-level", "d3d12-sync-interval",
    "d3d12-output-format", "d3d12-output-csp", "d3d12-output-mode",
    "d3d12-dxil", "d3d12-vrr", "d3d12-vrr-focus-only", "d3d12-vrr-min-rate",
    "d3d12-vrr-pause-refresh", "d3d12-vrr-report", "d3d12-test-display", "d3d12-test-display-vrr",
    "d3d12-test-display-dynamic",
    "frame-gen", "frame-gen-backend", "frame-gen-threshold",
    "frame-gen-max-ratio", "frame-gen-model", "frame-gen-ort-runtime",
    "frame-gen-flow-scale", "frame-gen-flow-div", "frame-gen-governor",
    "frame-gen-budget", "frame-gen-validate", "frame-gen-benchmark",
    "hdr-peak-rise-rate", "hdr-peak-fall-rate", "hdr-scene-cut-spatial",
    "perfprofiling", "sdr-in-hdr-transfer", "video-range-conversion",
    "video-start-prefill", "video-start-prefill-wait",
}

HEADING = re.compile(r"^``--([a-z0-9-]+)")
CLAIM = re.compile(r"\((?:[Dd]efault): ([^)]*)\)")
VALUE = re.compile(r"``([^`]+)``|([A-Za-z0-9_.+-]+)")


def documented_defaults(text: str) -> dict[str, str]:
    """Map fork option name to the default its man entry states."""
    found: dict[str, str] = {}
    names: list[str] = []
    claim: str | None = None

    def flush():
        if claim is not None:
            for name in names:
                if name in FORK_OPTIONS:
                    found[name] = claim

    for line in text.splitlines():
        heading = HEADING.match(line)
        # A section underline or any other option entry ends the current block.
        if not heading and line and not line.startswith(" ") and \
                (line.startswith("``") or set(line) <= set("-=")):
            flush()
            names, claim = [], None
            continue
        if heading:
            flush()
            names = [name for name in re.findall(r"``--([a-z0-9-]+)", line)]
            claim = None
            continue
        if names and claim is None:
            m = CLAIM.search(line)
            if m:
                value = VALUE.match(m.group(1).strip())
                if value:
                    claim = (value.group(1) or value.group(2)).strip().lower()
    flush()
    return found


def matches(documented: str, expected: str) -> bool:
    if documented == expected.lower():
        return True
    try:
        # Float defaults are documented with or without a trailing zero.
        return abs(float(documented) - float(expected)) < 1e-9
    except ValueError:
        return False


class DocumentedDefaults(unittest.TestCase):
    def test_documented_defaults_match_the_binary(self):
        found = documented_defaults(OPTIONS.read_text(encoding="utf-8"))
        self.assertGreaterEqual(
            len(found), 8,
            f"expected at least 8 documented fork defaults, parsed {sorted(found)}")
        for name, documented in sorted(found.items()):
            expected = EXPECTED.get(name)
            self.assertIsNotNone(
                expected, f"{name} is documented but missing from "
                          "VANILLA_DEFAULT_EXPECTED")
            with self.subTest(option=name):
                self.assertTrue(
                    matches(documented, expected),
                    f"DOCS/man/options.rst documents --{name} default as "
                    f"{documented!r}, the binary reports {expected!r} - state "
                    "the compiled default and move the shipped mpv.conf value "
                    "to DOCS/d3d12.md")


if __name__ == "__main__":
    unittest.main()
