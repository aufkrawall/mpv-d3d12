#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

"""Check that the maintained FFmpeg source patch is repeatable and detects drift."""

from pathlib import Path
import runpy
import unittest


builder = runpy.run_path(str(Path(__file__).resolve().parents[1] / "build-release.py"))
patch = builder["patch_ffmpeg_d3d12_mpeg2"]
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


if __name__ == "__main__":
    unittest.main()
