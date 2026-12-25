#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

"""Check that the maintained FFmpeg source patches are repeatable and detect drift."""

from pathlib import Path
import runpy
import subprocess
import unittest


builder = runpy.run_path(str(Path(__file__).resolve().parents[1] / "build-release.py"))
patch = builder["patch_ffmpeg_d3d12_mpeg2"]
patch_reference_only = builder["patch_ffmpeg_d3d12_reference_only"]
REFERENCE_ONLY_HUNKS = builder["FFMPEG_D3D12_REFERENCE_ONLY_HUNKS"]
patch_sync_header = builder["patch_ffmpeg_d3d11va_sync_header"]
patch_sync_hwcontext = builder["patch_ffmpeg_d3d11va_sync_hwcontext"]
patch_sync_dxva2 = builder["patch_ffmpeg_d3d11va_sync_dxva2"]
SYNC_HEADER_HUNKS = builder["FFMPEG_D3D11VA_SYNC_HEADER_HUNKS"]
SYNC_HWCONTEXT_HUNKS = builder["FFMPEG_D3D11VA_SYNC_HWCONTEXT_HUNKS"]
SYNC_DXVA2_HUNKS = builder["FFMPEG_D3D11VA_SYNC_DXVA2_HUNKS"]
REFERENCE_ONLY_ORIGINAL = "before\n" + "middle\n".join(old for old, _ in REFERENCE_ONLY_HUNKS) + "after\n"
ORIGINAL = (
    "before\n"
    "    ctx->used_mask = 0;\n\n"
    "    ff_dxva2_mpeg2_fill_picture_parameters(avctx, (AVDXVAContext *)ctx, &ctx_pic->pp);\n"
    "after\n"
)

REPO_ROOT = Path(__file__).resolve().parents[1]
FFMPEG_DIR = REPO_ROOT / "subprojects" / "ffmpeg"


def git_show_pristine(relpath: str) -> str | None:
    """Read the pristine HEAD content of a file in the FFmpeg checkout."""
    proc = subprocess.run(
        ["git", "-C", str(FFMPEG_DIR), "show", f"HEAD:{relpath}"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    return proc.stdout if proc.returncode == 0 else None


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


class FFmpegD3D11vaSyncPatch(unittest.TestCase):
    """The external-sync patch must apply cleanly, repeat idempotently and
    reject drift on all three patched files."""

    CASES = (
        ("header", patch_sync_header, SYNC_HEADER_HUNKS),
        ("hwcontext", patch_sync_hwcontext, SYNC_HWCONTEXT_HUNKS),
        ("dxva2", patch_sync_dxva2, SYNC_DXVA2_HUNKS),
    )

    @staticmethod
    def original(hunks):
        return "before\n" + "middle\n".join(old for old, _ in hunks) + "after\n"

    def test_apply_and_repeat(self):
        for name, patch_fn, hunks in self.CASES:
            with self.subTest(file=name):
                original = self.original(hunks)
                result = patch_fn(original)
                self.assertNotEqual(result, original)
                self.assertEqual(patch_fn(result), result)
                self.assertTrue(result.startswith("before\n"))
                self.assertTrue(result.endswith("after\n"))

    def test_missing_or_duplicated_anchor(self):
        for name, patch_fn, hunks in self.CASES:
            with self.subTest(file=name):
                original = self.original(hunks)
                first_old = hunks[0][0]
                for source in ("", original.replace(first_old, ""),
                               original + original):
                    with self.subTest(source=source[:40]):
                        with self.assertRaisesRegex(RuntimeError,
                                                    "patch anchor changed"):
                            patch_fn(source)

    def test_partial_or_modified_patch_is_rejected(self):
        for name, patch_fn, hunks in self.CASES:
            with self.subTest(file=name):
                original = self.original(hunks)
                result = patch_fn(original)
                old, new = hunks[-1]
                for source in (result.replace(new, old),
                               result + original,
                               result.replace(new[:60], new[:60] + "x", 1)):
                    with self.subTest(source=source[:40]):
                        with self.assertRaisesRegex(RuntimeError,
                                                    "patch anchor changed"):
                            patch_fn(source)

    def test_decode_signal_gated_on_submission_success(self):
        """The decode-fence signal must require a successful submission.

        Without the !result && SUCCEEDED(hr) gate, a failed commit or
        SubmitDecoderBuffers still signaled the fence and published a
        sync_decode_value, telling the renderer a surface was ready when the
        decode never happened.
        """
        original = self.original(SYNC_DXVA2_HUNKS)
        result = patch_sync_dxva2(original)
        self.assertIn("!result && SUCCEEDED(hr)", result)

    def test_transfer_data_download_waits_on_decode_fence(self):
        """CPU download must wait for the decode fence before reading."""
        original = self.original(SYNC_HWCONTEXT_HUNKS)
        result = patch_sync_hwcontext(original)
        self.assertIn("sync_desc->sync_decode_value", result)
        self.assertIn("ID3D11DeviceContext4_Wait", result)

    def test_transfer_data_upload_refused_with_external_sync(self):
        """CPU upload into a decode surface must fail loudly, not race."""
        original = self.original(SYNC_HWCONTEXT_HUNKS)
        result = patch_sync_hwcontext(original)
        self.assertIn("transfer_data_to) is unsupported", result)
        self.assertIn("return AVERROR(EINVAL)", result)

    def test_header_documents_vld_and_fence_contracts(self):
        """The header must document the VLD exclusion and fence contracts."""
        original = self.original(SYNC_HEADER_HUNKS)
        result = patch_sync_header(original)
        self.assertIn("AV_PIX_FMT_D3D11VA_VLD", result)
        self.assertIn("Decode-submission-only", result)
        self.assertIn("Fence liveness", result)

    def test_dxva2_checks_wait_and_signal_hresults(self):
        """dxva2.c must check Wait/Signal HRESULTs and publish only on success."""
        original = self.original(SYNC_DXVA2_HUNKS)
        result = patch_sync_dxva2(original)
        self.assertIn("if (FAILED(wait_hr))", result)
        self.assertIn("if (SUCCEEDED(sig_hr))", result)


@unittest.skipUnless(
    (FFMPEG_DIR / ".git").exists(),
    "FFmpeg checkout not present (test runs in the meson ffmpeg-source-patches gate)",
)
class FFmpegPristineSourceComparison(unittest.TestCase):
    """Apply the maintained patches to the pristine pinned sources (read via
    git show) and compare against the patched working-tree files.

    This catches patch-content drift that the synthetic tests cannot: the
    synthetic tests build their input from the hunk tuples themselves, so a
    hunk that no longer matches the real upstream source would still pass
    them. Comparing against git show HEAD:... anchors the patches to the
    actual pinned revision.
    """

    CASES = (
        ("libavcodec/d3d12va_mpeg2.c", patch),
        ("libavcodec/d3d12va_decode.c", patch_reference_only),
        ("libavutil/hwcontext_d3d11va.h", patch_sync_header),
        ("libavutil/hwcontext_d3d11va.c", patch_sync_hwcontext),
        ("libavcodec/dxva2.c", patch_sync_dxva2),
    )

    def test_pristine_sources_apply_cleanly(self):
        """Every patch must apply to the pristine HEAD content, idempotently."""
        for relpath, patch_fn in self.CASES:
            with self.subTest(file=relpath):
                pristine = git_show_pristine(relpath)
                self.assertIsNotNone(pristine, f"cannot read HEAD:{relpath}")
                result = patch_fn(pristine)
                self.assertNotEqual(result, pristine, f"{relpath}: patch had no effect")
                self.assertEqual(patch_fn(result), result, f"{relpath}: not idempotent")

    def test_working_tree_matches_patched_pristine(self):
        """The working-tree files must equal patch(git show HEAD:file).

        If this fails, either the working tree was manually edited beyond the
        maintained patches or the patch content changed without re-applying.
        """
        for relpath, patch_fn in self.CASES:
            with self.subTest(file=relpath):
                pristine = git_show_pristine(relpath)
                self.assertIsNotNone(pristine, f"cannot read HEAD:{relpath}")
                expected = patch_fn(pristine)
                working = (FFMPEG_DIR / relpath).read_text(encoding="utf-8", errors="replace")
                self.assertEqual(
                    working,
                    expected,
                    f"{relpath}: working tree differs from patch(pristine HEAD); "
                    "revert and re-apply the maintained patches",
                )


if __name__ == "__main__":
    unittest.main()
