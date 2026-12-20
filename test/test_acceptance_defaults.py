#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

import os
from pathlib import Path
import runpy
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
HARNESS = runpy.run_path(str(ROOT / "TOOLS" / "d3d12-acceptance.py"))


def vanilla_errors_for(manifest: dict[str, str], stdout: str) -> list[str]:
    """Run the real parser/comparator with a small fake option list."""
    function = HARNESS["vanilla_default_errors"]
    globals_ = function.__globals__
    previous = globals_["VANILLA_DEFAULT_EXPECTED"]
    globals_["VANILLA_DEFAULT_EXPECTED"] = manifest
    try:
        with mock.patch.object(
            globals_["subprocess"], "run",
            return_value=SimpleNamespace(stdout=stdout),
        ):
            return function(Path("mpv"))
    finally:
        globals_["VANILLA_DEFAULT_EXPECTED"] = previous


class AcceptanceDefaults(unittest.TestCase):
    def test_required_vanilla_entries(self):
        expected = {
            "hwdec-codecs": "h264,vc1,hevc,vp8,vp9,av1,prores,prores_raw,ffv1,dpx,apv",
            "cscale-antiring": "0",
            "dscale-antiring": "0",
            "dscale-blur": "0",
            "tscale-blur": "0",
            "correct-downscaling": "yes",
            "linear-downscaling": "yes",
            "sigmoid-upscaling": "yes",
            "deinterlace": "no",
            "deinterlace-field-parity": "auto",
        }
        manifest = HARNESS["VANILLA_DEFAULT_EXPECTED"]
        for key, value in expected.items():
            with self.subTest(option=key):
                self.assertEqual(manifest.get(key), value)

    def test_built_binary_list_options(self):
        # Integrated validation can point this at a newly built binary. Without
        # one, skip explicitly rather than testing the manifest against itself.
        configured = os.environ.get("MPV_BINARY")
        binary = Path(configured) if configured else ROOT / "build" / "mpv.com"
        if not binary.is_file():
            self.skipTest(
                "mpv.com not found; set MPV_BINARY to a built binary for the "
                "real --list-options smoke test"
            )
        errors = HARNESS["vanilla_default_errors"](binary)
        self.assertEqual(errors, [])

    def test_print_precision_comparison(self):
        matches = HARNESS["default_value_matches"]
        self.assertTrue(matches("0.9813", "0.981251"))
        self.assertFalse(matches("0.0109", "0.01"))

        self.assertEqual(vanilla_errors_for(
            {"dscale-blur": "0.981251"},
            " --dscale-blur test (default: 0.9813)\n",
        ), [])
        errors = vanilla_errors_for(
            {"frame-gen-threshold": "0.01"},
            " --frame-gen-threshold test (default: 0.0109)\n",
        )
        self.assertEqual(len(errors), 1)
        self.assertIn("frame-gen-threshold", errors[0])

    def test_shipped_defaults_and_reverse_guard(self):
        shipped_errors = HARNESS["shipped_default_errors"]
        self.assertEqual(shipped_errors(ROOT), [])

        with tempfile.TemporaryDirectory() as temporary:
            repo = Path(temporary)
            (repo / "etc").mkdir()
            source = (ROOT / "etc" / "mpv-d3d12.conf").read_text(encoding="utf-8")
            (repo / "etc" / "mpv-d3d12.conf").write_text(
                source + "unexpected-option=yes\n", encoding="utf-8")
            errors = shipped_errors(repo)

        self.assertEqual(len(errors), 1)
        self.assertIn("unexpected-option", errors[0])
        self.assertIn("SHIPPED_DEFAULT_EXPECTED", errors[0])


if __name__ == "__main__":
    unittest.main()
