#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

"""Check that the maintained FFmpeg source patches are repeatable and detect drift."""

from pathlib import Path
import runpy
import unittest


builder = runpy.run_path(str(Path(__file__).resolve().parents[1] / "build-release.py"))
patch = builder["patch_ffmpeg_d3d12_mpeg2"]
patch_reference_only = builder["patch_ffmpeg_d3d12_reference_only"]
REFERENCE_ONLY_HUNKS = builder["FFMPEG_D3D12_REFERENCE_ONLY_HUNKS"]
REFERENCE_ONLY_ORIGINAL = "before\n" + "middle\n".join(old for old, _ in REFERENCE_ONLY_HUNKS) + "after\n"
ORIGINAL = (
    "before\n"
    "    ctx->used_mask = 0;\n\n"
    "    ff_dxva2_mpeg2_fill_picture_parameters(avctx, (AVDXVAContext *)ctx, &ctx_pic->pp);\n"
    "after\n"
)


class FFmpegMpeg2Patch(unittest.TestCase):
    def test_apply_and_repeat(self):
        result = patch(ORIGINAL)
        self.assertNotEqual(result, ORIGINAL)
        self.assertEqual(patch(result), result)
        self.assertTrue(result.startswith("before\n"))
        self.assertTrue(result.endswith("after\n"))
        self.assertEqual(result.count("ctx->used_mask = 0;"), 1)

    def test_missing_or_duplicated_anchor(self):
        for source in ("", ORIGINAL.replace("ctx->used_mask = 0;", "ctx->used_mask = mask;"),
                       ORIGINAL + ORIGINAL):
            with self.subTest(source=source):
                with self.assertRaisesRegex(RuntimeError, "patch anchor changed"):
                    patch(source)

    def test_modified_patch_is_rejected(self):
        result = patch(ORIGINAL)
        for source in (result.replace("!s->last_pic.ptr->dummy", "s->last_pic.ptr->dummy"),
                       result + ORIGINAL, result + result):
            with self.subTest(source=source):
                with self.assertRaisesRegex(RuntimeError, "patch anchor changed"):
                    patch(source)


class FFmpegReferenceOnlyPatch(unittest.TestCase):
    def test_apply_and_repeat(self):
        result = patch_reference_only(REFERENCE_ONLY_ORIGINAL)
        self.assertEqual(patch_reference_only(result), result)
        self.assertTrue(result.startswith("before\n"))
        self.assertTrue(result.endswith("after\n"))
        self.assertEqual(result.count("middle\n"), len(REFERENCE_ONLY_HUNKS) - 1)
        self.assertNotIn("i < ctx->max_num_ref; i++) {\n        if (reference_only_map", result)
        self.assertIn("reference_only_map[i].output_resource == output_resource", result)

    def test_missing_or_duplicated_anchor(self):
        first_old = REFERENCE_ONLY_HUNKS[0][0]
        for source in ("", REFERENCE_ONLY_ORIGINAL.replace(first_old, ""),
                       REFERENCE_ONLY_ORIGINAL + REFERENCE_ONLY_ORIGINAL):
            with self.subTest(source=source):
                with self.assertRaisesRegex(RuntimeError, "patch anchor changed"):
                    patch_reference_only(source)

    def test_partial_or_modified_patch_is_rejected(self):
        result = patch_reference_only(REFERENCE_ONLY_ORIGINAL)
        old, new = REFERENCE_ONLY_HUNKS[-1]
        for source in (result.replace(new, old), result + REFERENCE_ONLY_ORIGINAL,
                       result.replace("reference_only_map[i].used = 1;\n            return",
                                      "return")):
            with self.subTest(source=source):
                with self.assertRaisesRegex(RuntimeError, "patch anchor changed"):
                    patch_reference_only(source)


if __name__ == "__main__":
    unittest.main()
