#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

"""Check that the maintained AOM build-order patch is repeatable and detects drift."""

from pathlib import Path
import runpy
import unittest


builder = runpy.run_path(str(Path(__file__).resolve().parents[1] / "build-release.py"))
patch = builder["patch_aom_rtcd_order"]
block = builder["AOM_RTCD_ORDER_CMAKE"]
ORIGINAL = (
    "add_library(aom_rtcd OBJECT ${AOM_RTCD_SOURCES})\n"
    "add_dependencies(aom_av1_common aom_rtcd)\n"
    "setup_aom_install_targets()\n"
)


class AomRtcdOrderPatch(unittest.TestCase):
    def test_apply_and_repeat(self):
        result = patch(ORIGINAL)
        self.assertTrue(result.startswith(ORIGINAL))
        self.assertTrue(result.endswith(block))
        self.assertEqual(patch(result), result)
        for header in ("aom_dsp_rtcd.h", "aom_scale_rtcd.h", "av1_rtcd.h"):
            self.assertIn(f'"${{AOM_CONFIG_DIR}}/config/{header}"', result)
        self.assertIn("MANUALLY_ADDED_DEPENDENCIES", result)
        self.assertIn("message(FATAL_ERROR", result)

    def test_missing_or_duplicated_anchor(self):
        for source in ("", ORIGINAL.replace("aom_rtcd OBJECT", "aom_rtcd STATIC"),
                       ORIGINAL + ORIGINAL):
            with self.subTest(source=source):
                with self.assertRaisesRegex(RuntimeError, "patch anchor changed"):
                    patch(source)

    def test_modified_patch_is_rejected(self):
        result = patch(ORIGINAL)
        for source in (result.replace("IN_LIST", "IN_LIST_X"), result + "\nlater()\n",
                       result + block):
            with self.subTest(source=source):
                with self.assertRaisesRegex(RuntimeError, "patch anchor changed"):
                    patch(source)


if __name__ == "__main__":
    unittest.main()
