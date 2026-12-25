#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

"""Check that the libxml2 thread test patch is repeatable and detects drift."""

from pathlib import Path
import runpy
import unittest


builder = runpy.run_path(str(Path(__file__).resolve().parents[1] / "build-release.py"))
patch = builder["patch_libxml2_runtest"]
ORIGINAL = "int okay = 1;\n" + builder["LIBXML2_RUNTEST_ANCHOR"] + "#endif\n"


class Libxml2RuntestPatch(unittest.TestCase):
    def test_apply_and_repeat(self):
        result = patch(ORIGINAL)
        self.assertLess(result.index("params->okay = okay;"),
                        result.index("xmlResetLastError();"))
        self.assertLess(result.index("xmlResetLastError();"),
                        result.index("return(NULL);"))
        self.assertEqual(patch(result), result)

    def test_drift(self):
        for source in ("", ORIGINAL + ORIGINAL,
                       ORIGINAL.replace("okay = okay", "okay = 1"),
                       patch(ORIGINAL).replace("xmlResetLastError", "xmlOther")):
            with self.subTest(source=source):
                with self.assertRaisesRegex(RuntimeError, "patch anchor changed"):
                    patch(source)

    def test_source_in_tree(self):
        # The upstream test itself, if this checkout has it already.
        directory = builder["libxml2_directory"]()
        source = builder["SUBPROJECTS"] / (directory or "") / "runtest.c"
        if not directory or not source.is_file():
            self.skipTest("libxml2 is not extracted")
        text = patch(source.read_text(encoding="utf-8"))
        self.assertEqual(text.count("xmlResetLastError();\n    return(NULL);"), 1)


if __name__ == "__main__":
    unittest.main()
