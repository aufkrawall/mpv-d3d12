#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

"""Tests for build-release.py infrastructure.

Two layers:
- Pure-function tests for URL sanitization, branch/tag/SHA classification,
  wrap parsing, and patch function idempotency.
- Production-level tests that override the module globals (ROOT, SUBPROJECTS,
  BUILD_DIR) to temporary directories and call the real production functions
  (branch_tracking_subprojects, refresh_subprojects, ensure_libplacebo,
  record_build_inputs, consumed_subprojects_from_build, _wrap_file_hashes,
  check_ffmpeg_revision_current, _cached_compiler_from_ninja).

No build, no network, no real subprojects are touched.
"""

import hashlib
import io
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tarfile
import tempfile
import unittest
import unittest.mock
import zipfile


BUILDER_PATH = str(Path(__file__).resolve().parents[1] / "build-release.py")
builder = runpy.run_path(BUILDER_PATH)

sanitize_remote_url = builder["sanitize_remote_url"]
_is_branch_revision = builder["_is_branch_revision"]
_parse_wrap_git_revision = builder["_parse_wrap_git_revision"]
patch_shaderc_third_party = builder["patch_shaderc_third_party"]
patch_x265_version_cmake = builder["patch_x265_version_cmake"]
patch_x265_source_cmake = builder["patch_x265_source_cmake"]
patch_x265_md5 = builder["patch_x265_md5"]
patch_x265_root_cmake = builder["patch_x265_root_cmake"]
patch_aom_rtcd_order = builder["patch_aom_rtcd_order"]
SCRIPT_OWNED_PATCHES = builder["SCRIPT_OWNED_PATCHES"]
X265_ROOT_CMAKE_SHIM = builder["X265_ROOT_CMAKE_SHIM"]
_SHADERC_OLD = builder["_SHADERC_OLD"]
_SHADERC_NEW = builder["_SHADERC_NEW"]


def git(cwd: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", "-C", str(cwd), *args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def make_repo(path: Path, files: dict[str, str], branch: str = "master") -> None:
    """Create a scratch git repo with an initial commit."""
    path.mkdir(parents=True, exist_ok=True)
    subprocess.run(["git", "init", "-b", branch, str(path)],
                   capture_output=True, check=True)
    git(path, "config", "user.email", "test@example.com")
    git(path, "config", "user.name", "Test")
    for relpath, content in files.items():
        target = path / relpath
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content, encoding="utf-8", newline="\n")
    git(path, "add", "-A")
    git(path, "commit", "-m", "initial")


class SanitizeRemoteUrl(unittest.TestCase):
    def test_clean_https_unchanged(self):
        url = "https://github.com/aufkrawall/mpv-d3d12.git"
        self.assertEqual(sanitize_remote_url(url), url)

    def test_https_userinfo_stripped(self):
        self.assertEqual(
            sanitize_remote_url("https://user:pass@github.com/repo.git"),
            "https://github.com/repo.git",
        )
        self.assertEqual(
            sanitize_remote_url("https://oauth2:glpat-secret@gitlab.com/repo.git"),
            "https://gitlab.com/repo.git",
        )
        self.assertEqual(
            sanitize_remote_url("https://token@github.com/repo.git"),
            "https://github.com/repo.git",
        )

    def test_https_userinfo_no_path(self):
        self.assertEqual(
            sanitize_remote_url("https://user:pass@github.com"),
            "https://github.com",
        )

    def test_ssh_scp_syntax_preserved(self):
        # The user in scp-like SSH syntax is not a credential.
        url = "git@github.com:aufkrawall/libplacebo.git"
        self.assertEqual(sanitize_remote_url(url), url)

    def test_ssh_url_userinfo_stripped(self):
        self.assertEqual(
            sanitize_remote_url("ssh://git@github.com/aufkrawall/libplacebo.git"),
            "ssh://github.com/aufkrawall/libplacebo.git",
        )
        self.assertEqual(
            sanitize_remote_url("ssh://user:secret@host.example.com/repo.git"),
            "ssh://host.example.com/repo.git",
        )

    def test_absolute_local_paths_redacted(self):
        """Absolute local paths embed the username; they must be redacted."""
        self.assertEqual(sanitize_remote_url("C:/Users/test/repo"), "<local-path>")
        self.assertEqual(sanitize_remote_url("C:\\Users\\test\\repo"), "<local-path>")
        self.assertEqual(sanitize_remote_url("/home/username/repo"), "<local-path>")

    def test_relative_local_paths_kept(self):
        self.assertEqual(sanitize_remote_url("../relative/repo"), "../relative/repo")
        self.assertEqual(sanitize_remote_url("./local/repo"), "./local/repo")

    def test_empty_unchanged(self):
        self.assertEqual(sanitize_remote_url(""), "")

    def test_no_credentials_in_output(self):
        """No form may leak a password, token, or local username."""
        secrets = ["pass", "glpat-secret", "token", "secret", "hunter2",
                   "Users/test", "home/username", "testuser"]
        inputs = [
            "https://user:pass@github.com/repo.git",
            "https://oauth2:glpat-secret@gitlab.com/repo.git",
            "https://token@github.com/repo.git",
            "ssh://user:secret@host.example.com/repo.git",
            "ssh://user:hunter2@host.example.com/repo.git",
            "C:/Users/test/repo",
            "C:/Users/testuser/repo",
            "/home/username/repo",
        ]
        for url in inputs:
            result = sanitize_remote_url(url)
            for secret in secrets:
                self.assertNotIn(secret, result, f"{url} leaked {secret!r}")


class IsBranchRevision(unittest.TestCase):
    def test_branch_names(self):
        for rev in ("master", "main", "meson", "meson-9.0", "d3d12", "develop"):
            with self.subTest(rev=rev):
                self.assertTrue(_is_branch_revision(rev), f"{rev} should be a branch")

    def test_full_sha_is_pinned(self):
        self.assertFalse(
            _is_branch_revision("06830240f7a70599053f47b5f10af543e8c3daf6")
        )
        self.assertFalse(
            _is_branch_revision("7cb50518315d038e0f8c585f9ea11195cbea7553")
        )

    def test_short_sha_is_pinned(self):
        self.assertFalse(_is_branch_revision("0683024"))
        self.assertFalse(_is_branch_revision("7cb5051"))

    def test_version_tags_are_pinned(self):
        for rev in ("v1.5.4", "v2023.4.0", "v4.0.0", "n12.1.14.1", "1.2.3"):
            with self.subTest(rev=rev):
                self.assertFalse(_is_branch_revision(rev), f"{rev} should be a tag")

    def test_git_based_detection_with_checkout(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            make_repo(repo, {"file.txt": "content\n"})
            git(repo, "tag", "v1.0.0")
            git(repo, "branch", "feature-branch")
            self.assertTrue(_is_branch_revision("feature-branch", repo))
            self.assertTrue(_is_branch_revision("master", repo))
            self.assertFalse(_is_branch_revision("v1.0.0", repo))


class ParseWrapGitRevision(unittest.TestCase):
    def test_direct_wrap_git(self):
        with tempfile.TemporaryDirectory() as tmp:
            wrap = Path(tmp) / "foo.wrap"
            wrap.write_text(
                "[wrap-git]\nurl = https://example.com/foo\nrevision = main\ndepth = 1\n",
                encoding="utf-8",
            )
            result = _parse_wrap_git_revision(wrap)
            self.assertEqual(result, ("foo", "main"))

    def test_wrap_git_default_revision(self):
        with tempfile.TemporaryDirectory() as tmp:
            wrap = Path(tmp) / "foo.wrap"
            wrap.write_text(
                "[wrap-git]\nurl = https://example.com/foo\ndepth = 1\n",
                encoding="utf-8",
            )
            result = _parse_wrap_git_revision(wrap)
            self.assertEqual(result, ("foo", "master"))

    def test_wrap_redirect_followed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            redirect = root / "gperf.wrap"
            redirect.write_text(
                "[wrap-redirect]\nfilename = fontconfig-2.16.2/subprojects/gperf.wrap\n",
                encoding="utf-8",
            )
            inner_dir = root / "fontconfig-2.16.2" / "subprojects"
            inner_dir.mkdir(parents=True)
            inner = inner_dir / "gperf.wrap"
            inner.write_text(
                "[wrap-git]\nurl = https://gitlab.freedesktop.org/tpm/gperf.git\n"
                "revision = meson\ndepth = 1\n",
                encoding="utf-8",
            )
            result = _parse_wrap_git_revision(redirect)
            self.assertEqual(result, ("gperf", "meson"))

    def test_wrap_file_returns_none(self):
        with tempfile.TemporaryDirectory() as tmp:
            wrap = Path(tmp) / "foo.wrap"
            wrap.write_text(
                "[wrap-file]\ndirectory = foo-1.0\nsource_url = https://example.com/foo.tar.xz\n",
                encoding="utf-8",
            )
            self.assertIsNone(_parse_wrap_git_revision(wrap))

    def test_redirect_loop_returns_none(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            a = root / "a.wrap"
            b = root / "b.wrap"
            a.write_text("[wrap-redirect]\nfilename = b.wrap\n", encoding="utf-8")
            b.write_text("[wrap-redirect]\nfilename = a.wrap\n", encoding="utf-8")
            self.assertIsNone(_parse_wrap_git_revision(a))

    def test_missing_file_returns_none(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertIsNone(_parse_wrap_git_revision(Path(tmp) / "nonexistent.wrap"))


class ScriptOwnedPatchFunctions(unittest.TestCase):
    def test_shaderc_patch(self):
        original = f"before\n{_SHADERC_OLD}after\n"
        result = patch_shaderc_third_party(original)
        self.assertIn(_SHADERC_NEW, result)
        self.assertNotIn(_SHADERC_OLD, result)
        self.assertEqual(patch_shaderc_third_party(result), result)

    def test_shaderc_patch_anchor_drift(self):
        with self.assertRaisesRegex(RuntimeError, "anchor changed"):
            patch_shaderc_third_party("no anchor here\n")

    def test_x265_version_cmake(self):
        original = (
            'if(TRUE)\n'
            'elseif(GIT_ARCHETYPE STREQUAL "2")\n'
            'elseif(HG_ARCHETYPE STREQUAL "2")\n'
            "endif()\n"
        )
        result = patch_x265_version_cmake(original)
        self.assertNotIn('GIT_ARCHETYPE STREQUAL "2"', result)
        self.assertEqual(patch_x265_version_cmake(result), result)

    def test_x265_md5(self):
        original = "void f() {\n    register uint32_t a, b, c, d;\n}\n"
        result = patch_x265_md5(original)
        self.assertNotIn("register uint32_t", result)
        self.assertIn("uint32_t a, b, c, d;", result)
        self.assertEqual(patch_x265_md5(result), result)

    def test_x265_root_cmake_is_fixed_shim(self):
        self.assertEqual(patch_x265_root_cmake("anything\n"), X265_ROOT_CMAKE_SHIM)
        self.assertEqual(patch_x265_root_cmake(X265_ROOT_CMAKE_SHIM), X265_ROOT_CMAKE_SHIM)

    def test_x265_source_cmake_idempotent(self):
        original = "cmake_policy(SET CMP0025 OLD)\ncmake_policy(SET CMP0054 OLD)\n"
        result = patch_x265_source_cmake(original)
        self.assertIn("CMP0025 NEW", result)
        self.assertIn("CMP0054 NEW", result)
        self.assertEqual(patch_x265_source_cmake(result), result)

    def test_aom_rtcd_order(self):
        original = "cmake_minimum_required(VERSION 3.12)\nadd_library(aom_rtcd OBJECT foo.c)\n"
        result = patch_aom_rtcd_order(original)
        self.assertIn("mpv build-release: order AOM RTCD", result)
        self.assertEqual(patch_aom_rtcd_order(result), result)

    def test_script_owned_patches_registry_shape(self):
        for subproject, files in SCRIPT_OWNED_PATCHES.items():
            for relpath, fn in files.items():
                with self.subTest(subproject=subproject, file=relpath):
                    self.assertTrue(callable(fn))
        self.assertNotIn("libjxl-cmake", SCRIPT_OWNED_PATCHES)
        self.assertNotIn("ffmpeg", SCRIPT_OWNED_PATCHES)
        self.assertNotIn("vulkan-loader", SCRIPT_OWNED_PATCHES)


# --- Production-level tests -------------------------------------------------
#
# These override the module globals (ROOT, SUBPROJECTS, BUILD_DIR) to point at
# temporary directories and call the real production functions. They catch
# report-versus-code gaps that pure-function tests cannot.


def fresh_builder() -> dict:
    """Load a fresh copy of build-release.py for isolated global overrides."""
    return runpy.run_path(BUILDER_PATH)


class ProductionTestBase(unittest.TestCase):
    """Base class that redirects the builder's path globals to a temp dir."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.subprojects = self.root / "subprojects"
        self.build_dir = self.root / "build"
        self.dist_dir = self.root / "dist"
        self.subprojects.mkdir(parents=True)
        self.build_dir.mkdir(parents=True)
        self.b = fresh_builder()
        # Override the path globals in the function's shared namespace.
        for fn_name in ("branch_tracking_subprojects", "refresh_subprojects",
                        "ensure_libplacebo", "record_build_inputs",
                        "consumed_subprojects_from_build", "_wrap_file_hashes",
                        "check_ffmpeg_revision_current",
                        "_cached_compiler_from_ninja", "meson_setup",
                        "sanitize_remote_url"):
            fn = self.b.get(fn_name)
            if fn is not None and callable(fn):
                g = fn.__globals__
                g["ROOT"] = self.root
                g["SUBPROJECTS"] = self.subprojects
                g["BUILD_DIR"] = self.build_dir
                g["DIST_DIR"] = self.dist_dir

    def tearDown(self):
        self.tmp.cleanup()

    def make_checkout(self, name: str, files: dict[str, str],
                      branch: str = "master") -> Path:
        path = self.subprojects / name
        make_repo(path, files, branch=branch)
        return path

    def write_wrap(self, name: str, content: str) -> Path:
        wrap = self.subprojects / name
        wrap.write_text(content, encoding="utf-8", newline="\n")
        return wrap


class BranchTrackingProduction(ProductionTestBase):
    """Production tests for branch_tracking_subprojects()."""

    def test_template_pin_overrides_on_disk_drift(self):
        """vulkan-loader: template pins a SHA, on-disk wrap drifted to main.

        Regression test for the critical bug: the union of template + on-disk
        revisions made the pinned vulkan-loader checkout refreshable,
        re-breaking FFmpeg's hwcontext_vulkan.c.
        """
        # Real git checkout for vulkan-loader (so it would be refreshable)
        self.make_checkout("vulkan-loader", {"CMakeLists.txt": "cmake\n"})
        # On-disk wrap has DRIFTED to revision=main (template pins a SHA)
        self.write_wrap("vulkan-loader.wrap",
                        "[wrap-git]\nurl = https://github.com/KhronosGroup/Vulkan-Loader\n"
                        "revision = main\ndepth = 1\nmethod = cmake\n")
        result = self.b["branch_tracking_subprojects"]()
        self.assertNotIn("vulkan-loader", result,
                         "template pin must override on-disk drift")

    def test_ffmpeg_pin_overrides_on_disk_drift(self):
        """ffmpeg: same drift scenario as vulkan-loader."""
        self.make_checkout("ffmpeg", {"meson.build": "project()\n"})
        self.write_wrap("ffmpeg.wrap",
                        "[wrap-git]\nurl = https://example.com/ffmpeg\n"
                        "revision = main\ndepth = 1\n")
        result = self.b["branch_tracking_subprojects"]()
        self.assertNotIn("ffmpeg", result)

    def test_effective_graph_includes_gperf_and_subrandr(self):
        """gperf (via wrap-redirect) and subrandr (explicit clone) included."""
        # gperf checkout + wrap-redirect chain through fontconfig
        self.make_checkout("gperf", {"Makefile": "all\n"})
        self.write_wrap("gperf.wrap",
                        "[wrap-redirect]\n"
                        "filename = fontconfig-2.16.2/subprojects/gperf.wrap\n")
        inner = self.subprojects / "fontconfig-2.16.2" / "subprojects"
        inner.mkdir(parents=True)
        (inner / "gperf.wrap").write_text(
            "[wrap-git]\nurl = https://gitlab.freedesktop.org/tpm/gperf.git\n"
            "revision = meson\ndepth = 1\n",
            encoding="utf-8", newline="\n",
        )
        # subrandr checkout (explicit clone, no wrap)
        self.make_checkout("subrandr", {"Cargo.toml": "[package]\n"})
        result = self.b["branch_tracking_subprojects"]()
        self.assertIn("gperf", result)
        self.assertIn("subrandr", result)

    def test_pinned_checkouts_excluded(self):
        """Pinned revisions (SHA, tag) are never refreshable."""
        self.make_checkout("vulkan-loader", {"CMakeLists.txt": "cmake\n"})
        self.make_checkout("ffmpeg", {"meson.build": "project()\n"})
        self.make_checkout("vpl-cmake", {"CMakeLists.txt": "cmake\n"})
        self.write_wrap("vpl-cmake.wrap",
                        "[wrap-git]\nurl = https://github.com/oneapi-src/oneVPL\n"
                        "revision = v2023.4.0\ndepth = 1\n")
        result = self.b["branch_tracking_subprojects"]()
        self.assertNotIn("vulkan-loader", result)
        self.assertNotIn("ffmpeg", result)
        self.assertNotIn("vpl-cmake", result)

    def test_shim_directory_not_refreshable(self):
        """x265/ is a shim (no .git); x265-cmake/ is the real checkout.

        The on-disk x265.wrap is a wrap-git that would classify 'x265' as
        branch-following, but subprojects/x265/ has no .git (it is the meson
        shim directory). Only x265-cmake is refreshable.
        """
        # Shim directory: no .git
        shim = self.subprojects / "x265"
        shim.mkdir(parents=True)
        (shim / "meson.build").write_text("project('x265')\n", encoding="utf-8")
        # Real checkout
        self.make_checkout("x265-cmake", {"source/CMakeLists.txt": "cmake\n"})
        # On-disk wraps for both names
        self.write_wrap("x265.wrap",
                        "[wrap-git]\nurl = https://github.com/videolan/x265\n"
                        "revision = master\ndepth = 1\n")
        self.write_wrap("x265-cmake.wrap",
                        "[wrap-git]\nurl = https://github.com/videolan/x265\n"
                        "revision = master\ndepth = 1\n")
        result = self.b["branch_tracking_subprojects"]()
        self.assertNotIn("x265", result, "shim directory must not be refreshable")
        self.assertIn("x265-cmake", result)

    def test_branch_following_wraps_included(self):
        """Normal branch-following wraps are refreshable."""
        for name in ("libass", "dav1d", "aom-cmake", "libjxl-cmake", "spirv-cross"):
            self.make_checkout(name, {"file.txt": "content\n"})
        result = self.b["branch_tracking_subprojects"]()
        for name in ("libass", "dav1d", "aom-cmake", "libjxl-cmake", "spirv-cross"):
            self.assertIn(name, result)


class ConsumedSubprojectsProduction(ProductionTestBase):
    """Production tests for consumed_subprojects_from_build().

    Consumption is derived from actual build.ninja path evidence, not wrap
    existence. These tests write fake build.ninja files and verify the
    classification.
    """

    def _write_ninja(self, paths: list[str]) -> None:
        """Write a fake build.ninja containing the given subproject paths."""
        lines = ["rule c_COMPILER\n command = \"clang-cl\" $ARGS\n"]
        for p in paths:
            lines.append(f"build {p}: c_COMPILER\n")
        (self.build_dir / "build.ninja").write_text(
            "\n".join(lines), encoding="utf-8", newline="\n"
        )

    def test_selected_vs_duplicate(self):
        """rubberband in ninja, rubberband-cmake absent: only rubberband consumed."""
        self.make_checkout("rubberband", {"file.txt": "content\n"})
        self.make_checkout("rubberband-cmake", {"file.txt": "content\n"})
        self._write_ninja(["../subprojects/rubberband/lib/rubberband.c"])
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertTrue(verified)
        self.assertIn("rubberband", consumed)
        self.assertNotIn("rubberband-cmake", consumed)

    def test_disabled_vs_enabled_zimg(self):
        """zimg-cmake absent when disabled, present when ninja references it."""
        self.make_checkout("zimg-cmake", {"file.txt": "content\n"})
        # Disabled: no zimg paths in ninja
        self._write_ninja(["../subprojects/ffmpeg/libavcodec/dxva2.c"])
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertTrue(verified)
        self.assertNotIn("zimg-cmake", consumed)
        # Enabled: zimg paths appear in ninja
        self._write_ninja([
            "../subprojects/ffmpeg/libavcodec/dxva2.c",
            "../subprojects/zimg-cmake/src/zimg.c",
        ])
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertTrue(verified)
        self.assertIn("zimg-cmake", consumed)

    def test_disabled_vs_enabled_sixel(self):
        """libsixel-cmake absent when disabled, present when enabled."""
        self.make_checkout("libsixel-cmake", {"file.txt": "content\n"})
        self._write_ninja(["../subprojects/ffmpeg/libavcodec/dxva2.c"])
        consumed, _ = self.b["consumed_subprojects_from_build"]()
        self.assertNotIn("libsixel-cmake", consumed)
        self._write_ninja(["../subprojects/libsixel-cmake/src/sixel.c"])
        consumed, _ = self.b["consumed_subprojects_from_build"]()
        self.assertIn("libsixel-cmake", consumed)

    def test_backslash_paths_normalized(self):
        """Backslash path separators in ninja are normalized."""
        self.make_checkout("ffmpeg", {"meson.build": "project()\n"})
        (self.build_dir / "build.ninja").write_text(
            "build ..\\subprojects\\ffmpeg\\libavcodec\\dxva2.c: c_COMPILER\n",
            encoding="utf-8", newline="\n",
        )
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertTrue(verified)
        self.assertIn("ffmpeg", consumed)

    def test_missing_ninja_unverified(self):
        """No build.ninja: verified=False, empty set, no wrap guessing."""
        self.make_checkout("ffmpeg", {"meson.build": "project()\n"})
        self.make_checkout("rubberband", {"file.txt": "content\n"})
        # No build.ninja written
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertFalse(verified)
        self.assertEqual(consumed, set())

    def test_checkasm_via_dav1d_paths(self):
        """checkasm appears through dav1d's subprojects paths in ninja."""
        self.make_checkout("checkasm", {"file.txt": "content\n"})
        self.make_checkout("dav1d", {"file.txt": "content\n"})
        self._write_ninja([
            "../subprojects/dav1d/src/init.c",
            "../subprojects/checkasm/checkasm.c",
        ])
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertTrue(verified)
        self.assertIn("checkasm", consumed)
        self.assertIn("dav1d", consumed)

    def test_shim_directory_not_a_checkout(self):
        """Shim directories (no .git) are never in the consumed set."""
        shim = self.subprojects / "x265"
        shim.mkdir(parents=True)
        (shim / "meson.build").write_text("project('x265')\n", encoding="utf-8")
        self._write_ninja(["../subprojects/x265/meson.build"])
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertTrue(verified)
        self.assertNotIn("x265", consumed)

    def test_prefix_false_positive_prevented(self):
        """subprojects/ffmpeg/ must not match subprojects/ffmpeg-extra/."""
        self.make_checkout("ffmpeg", {"meson.build": "project()\n"})
        self.make_checkout("ffmpeg-extra", {"file.txt": "content\n"})
        # Only ffmpeg-extra appears; ffmpeg must NOT match
        self._write_ninja(["../subprojects/ffmpeg-extra/src/foo.c"])
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertTrue(verified)
        self.assertNotIn("ffmpeg", consumed)
        self.assertIn("ffmpeg-extra", consumed)

    def test_nested_path_does_not_prove_root_checkout(self):
        """A nested dav1d/subprojects/checkasm path is not the root checkout."""
        self.make_checkout("checkasm", {"file.txt": "content\n"})
        self.make_checkout("dav1d", {"file.txt": "content\n"})
        self._write_ninja([
            "../subprojects/dav1d/src/init.c",
            "../subprojects/dav1d/subprojects/checkasm/checkasm.c",
        ])
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertTrue(verified)
        self.assertIn("dav1d", consumed)
        self.assertNotIn("checkasm", consumed)

    def test_empty_ninja_unverified(self):
        """An empty build.ninja is unverified rather than all-unconsumed."""
        self.make_checkout("ffmpeg", {"meson.build": "project()\n"})
        (self.build_dir / "build.ninja").write_text("", encoding="utf-8")
        consumed, verified = self.b["consumed_subprojects_from_build"]()
        self.assertFalse(verified)
        self.assertEqual(consumed, set())


class WrapFileHashesProduction(ProductionTestBase):
    """Production tests for _wrap_file_hashes()."""

    def test_redirect_target_hashed(self):
        """Redirect targets (fontconfig's gperf.wrap) are included."""
        self.write_wrap("gperf.wrap",
                        "[wrap-redirect]\n"
                        "filename = fontconfig-2.16.2/subprojects/gperf.wrap\n")
        inner = self.subprojects / "fontconfig-2.16.2" / "subprojects"
        inner.mkdir(parents=True)
        (inner / "gperf.wrap").write_text(
            "[wrap-git]\nurl = https://example.com/gperf\nrevision = meson\n",
            encoding="utf-8", newline="\n",
        )
        result = self.b["_wrap_file_hashes"]()
        names = [name for name, _ in result]
        self.assertIn("gperf.wrap", names)
        self.assertIn("fontconfig-2.16.2/subprojects/gperf.wrap", names)

    def test_root_wraps_hashed(self):
        self.write_wrap("libass.wrap",
                        "[wrap-git]\nurl = https://example.com/libass\n"
                        "revision = master\n")
        result = self.b["_wrap_file_hashes"]()
        names = [name for name, _ in result]
        self.assertIn("libass.wrap", names)
        # Every entry has a 64-char SHA-256 hex digest
        for _, digest in result:
            self.assertEqual(len(digest), 64)


class CachedCompilerProduction(ProductionTestBase):
    """Production tests for _cached_compiler_from_ninja()."""

    def test_extracts_compiler_from_build_ninja(self):
        (self.build_dir / "build.ninja").write_text(
            "rule c_COMPILER\n"
            " command = \"clang-cl\" $ARGS /Fo$out \"/c\" $in\n"
            " deps = msvc\n",
            encoding="utf-8", newline="\n",
        )
        result = self.b["_cached_compiler_from_ninja"]()
        self.assertIsNotNone(result)
        self.assertIn("clang-cl", result)

    def test_extracts_ccache_launcher(self):
        (self.build_dir / "build.ninja").write_text(
            "rule c_COMPILER\n"
            " command = \"C:\\tools\\ccache.exe\" \"clang-cl\" $ARGS /Fo$out \"/c\" $in\n",
            encoding="utf-8", newline="\n",
        )
        result = self.b["_cached_compiler_from_ninja"]()
        self.assertIsNotNone(result)
        self.assertIn("ccache", result)

    def test_missing_build_ninja_returns_none(self):
        result = self.b["_cached_compiler_from_ninja"]()
        self.assertIsNone(result)


class CheckFfmpegRevisionProduction(ProductionTestBase):
    """Production tests for check_ffmpeg_revision_current()."""

    def test_clean_checkout_at_pin_passes(self):
        checkout = self.make_checkout("ffmpeg", {"meson.build": "project()\n"})
        head = git(checkout, "rev-parse", "HEAD").stdout.strip()
        # Override FFMPEG_REVISION to match
        for fn_name in ("check_ffmpeg_revision_current",):
            self.b[fn_name].__globals__["FFMPEG_REVISION"] = head
        # Should not raise
        self.b["check_ffmpeg_revision_current"]()

    def test_dirty_checkout_refuses_with_instructions(self):
        """Dirty tree + pin mismatch: refuses, no destructive instructions."""
        checkout = self.make_checkout("ffmpeg", {"meson.build": "project()\n"})
        # Make it dirty
        (checkout / "meson.build").write_text("dirty\n", encoding="utf-8")
        # Set pin to a different SHA
        for fn_name in ("check_ffmpeg_revision_current",):
            self.b[fn_name].__globals__["FFMPEG_REVISION"] = (
                "0123456789abcdef0123456789abcdef01234567"
            )
        with self.assertRaises(RuntimeError) as ctx:
            self.b["check_ffmpeg_revision_current"]()
        msg = str(ctx.exception)
        self.assertIn("uncommitted changes", msg)
        # Must NOT contain destructive cleanup commands
        self.assertNotIn("checkout -- .", msg)
        self.assertNotIn("build directory", msg.lower())
        self.assertNotIn("rm -rf", msg.lower())
        self.assertNotIn("delete subprojects", msg.lower())
        # Must suggest non-destructive recovery
        self.assertIn("diff", msg)

    def test_no_checkout_passes(self):
        for fn_name in ("check_ffmpeg_revision_current",):
            self.b[fn_name].__globals__["FFMPEG_REVISION"] = (
                "0123456789abcdef0123456789abcdef01234567"
            )
        # No ffmpeg checkout: should not raise
        self.b["check_ffmpeg_revision_current"]()

    def test_rev_parse_failure_raises(self):
        """Corrupt checkout (rev-parse fails) raises explicitly."""
        checkout = self.subprojects / "ffmpeg"
        checkout.mkdir(parents=True)
        (checkout / ".git").mkdir()
        # .git exists but is not a valid repo (no HEAD, no config)
        for fn_name in ("check_ffmpeg_revision_current",):
            self.b[fn_name].__globals__["FFMPEG_REVISION"] = (
                "0123456789abcdef0123456789abcdef01234567"
            )
        with self.assertRaises(RuntimeError) as ctx:
            self.b["check_ffmpeg_revision_current"]()
        self.assertIn("rev-parse", str(ctx.exception))


class EnsureLibplaceboProduction(ProductionTestBase):
    """Production tests for ensure_libplacebo()."""

    def test_ff_only_merge_on_behind_checkout(self):
        """Behind checkout is fast-forwarded by ensure_libplacebo(update=True)."""
        # Create a bare remote
        remote = self.root / "libplacebo-remote.git"
        subprocess.run(["git", "init", "--bare", str(remote)],
                       capture_output=True, check=True)
        seed = self.root / "seed"
        make_repo(seed, {"meson.build": "project('libplacebo')\n"})
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        # Clone the checkout
        checkout = self.subprojects / "libplacebo"
        subprocess.run(["git", "clone", str(remote), str(checkout)],
                       capture_output=True, check=True)
        git(checkout, "config", "user.email", "test@example.com")
        git(checkout, "config", "user.name", "Test")
        # Upstream moves ahead
        (seed / "meson.build").write_text(
            "project('libplacebo')\n# v2\n", encoding="utf-8", newline="\n"
        )
        git(seed, "add", "-A")
        git(seed, "commit", "-m", "v2")
        git(seed, "push", "origin", "master")
        # Override LIBPLACEBO_REPO/BRANCH and call production function
        g = self.b["ensure_libplacebo"].__globals__
        g["LIBPLACEBO_REPO"] = str(remote)
        g["LIBPLACEBO_BRANCH"] = "master"
        self.b["ensure_libplacebo"](update=True)
        # Verify the checkout was fast-forwarded
        content = (checkout / "meson.build").read_text(encoding="utf-8")
        self.assertIn("v2", content)

    def test_dirty_checkout_refuses(self):
        remote = self.root / "lp-dirty-remote.git"
        subprocess.run(["git", "init", "--bare", str(remote)],
                       capture_output=True, check=True)
        seed = self.root / "seed2"
        make_repo(seed, {"meson.build": "project('libplacebo')\n"})
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        checkout = self.subprojects / "libplacebo"
        subprocess.run(["git", "clone", str(remote), str(checkout)],
                       capture_output=True, check=True)
        (checkout / "meson.build").write_text("dirty\n", encoding="utf-8")
        g = self.b["ensure_libplacebo"].__globals__
        g["LIBPLACEBO_REPO"] = str(remote)
        g["LIBPLACEBO_BRANCH"] = "master"
        with self.assertRaises(RuntimeError) as ctx:
            self.b["ensure_libplacebo"](update=True)
        self.assertIn("dirty", str(ctx.exception))

    def test_diverged_checkout_refuses(self):
        remote = self.root / "lp-div-remote.git"
        subprocess.run(["git", "init", "--bare", str(remote)],
                       capture_output=True, check=True)
        seed = self.root / "seed3"
        make_repo(seed, {"meson.build": "project('libplacebo')\n"})
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        checkout = self.subprojects / "libplacebo"
        subprocess.run(["git", "clone", str(remote), str(checkout)],
                       capture_output=True, check=True)
        git(checkout, "config", "user.email", "test@example.com")
        git(checkout, "config", "user.name", "Test")
        # Local commit
        (checkout / "local.txt").write_text("local\n", encoding="utf-8")
        git(checkout, "add", "local.txt")
        git(checkout, "commit", "-m", "local")
        # Upstream moves ahead
        (seed / "meson.build").write_text(
            "project('libplacebo')\n# v2\n", encoding="utf-8", newline="\n"
        )
        git(seed, "add", "-A")
        git(seed, "commit", "-m", "v2")
        git(seed, "push", "origin", "master")
        g = self.b["ensure_libplacebo"].__globals__
        g["LIBPLACEBO_REPO"] = str(remote)
        g["LIBPLACEBO_BRANCH"] = "master"
        with self.assertRaises(RuntimeError) as ctx:
            self.b["ensure_libplacebo"](update=True)
        self.assertIn("fast-forward", str(ctx.exception))

    def test_no_update_keeps_existing(self):
        checkout = self.make_checkout("libplacebo", {"meson.build": "project()\n"})
        # update=False: should not touch the checkout
        self.b["ensure_libplacebo"](update=False)
        # Verify HEAD unchanged (no fetch/merge happened)
        self.assertTrue((checkout / ".git").exists())


class RecordBuildInputsProduction(ProductionTestBase):
    """Production tests for record_build_inputs()."""

    def setUp(self):
        super().setUp()
        # record_build_inputs reads MPV_VERSION from ROOT
        (self.root / "MPV_VERSION").write_text("0.0.0-test\n", encoding="utf-8")

    def test_pinned_consumed_in_main_section(self):
        """Pinned but consumed checkouts appear in the main manifest section."""
        self.make_checkout("ffmpeg", {"meson.build": "project()\n"})
        self.make_checkout("vulkan-loader", {"CMakeLists.txt": "cmake\n"})
        manifest = self.b["record_build_inputs"]()
        content = manifest.read_text(encoding="utf-8")
        # Both should be in the main section, not the unconsumed section
        unconsumed_marker = "not consumed by this build"
        if unconsumed_marker in content:
            unconsumed_section = content.split(unconsumed_marker)[1]
            self.assertNotIn("ffmpeg", unconsumed_section)
            self.assertNotIn("vulkan-loader", unconsumed_section)

    def test_local_path_origin_redacted(self):
        """A checkout with a local-path origin must not leak the username."""
        checkout = self.make_checkout("libass", {"file.txt": "content\n"})
        git(checkout, "remote", "add", "origin", "C:/Users/SecretName/repo")
        manifest = self.b["record_build_inputs"]()
        content = manifest.read_text(encoding="utf-8")
        self.assertNotIn("SecretName", content)

    def test_credential_url_origin_sanitized(self):
        checkout = self.make_checkout("libass", {"file.txt": "content\n"})
        git(checkout, "remote", "add", "origin",
            "https://user:secret-token@github.com/repo.git")
        manifest = self.b["record_build_inputs"]()
        content = manifest.read_text(encoding="utf-8")
        self.assertNotIn("secret-token", content)
        self.assertNotIn("user:", content)


# --- Mocked-run production tests -------------------------------------------
#
# These replace the builder's run() with a recording mock so the actual
# production functions (refresh_subprojects, meson_setup, main) can be
# called end-to-end without invoking real subprocesses for the steps that
# would need network/build tools. Git operations on scratch repos still run
# for real where the production code path requires them.


class MockRun:
    """Records calls and returns configurable CompletedProcess results."""

    def __init__(self, real_run, responses=None):
        self.real_run = real_run
        self.responses = responses or {}
        self.calls = []

    def __call__(self, args, env=None, cwd=None, check=True, stream=True):
        self.calls.append((list(args), cwd))
        key = " ".join(str(a) for a in args)
        for pattern, response in self.responses.items():
            if pattern in key:
                if callable(response):
                    return response(args, cwd)
                return response
        return self.real_run(args, env=env, cwd=cwd, check=check, stream=stream)


def make_completed(returncode=0, stdout="", stderr=""):
    import subprocess as sp
    return sp.CompletedProcess(args=[], returncode=returncode,
                               stdout=stdout, stderr=stderr)


class RefreshSubprojectsProduction(ProductionTestBase):
    """Production tests calling refresh_subprojects() with mocked run()."""

    def _setup_builder_with_mock(self, responses=None):
        """Override run() in the builder globals with a recording mock."""
        import subprocess as sp
        real_run = self.b["run"]
        mock = MockRun(real_run, responses)
        for fn_name in ("refresh_subprojects", "branch_tracking_subprojects"):
            fn = self.b.get(fn_name)
            if fn:
                fn.__globals__["run"] = mock
        return mock

    def test_verified_script_owned_revert_then_merge(self):
        """Dirty checkout with only script-owned edits is reverted and merged.

        Calls the real refresh_subprojects() end-to-end against a scratch
        aom-cmake checkout with the RTCD patch applied and upstream ahead.
        """
        import subprocess as sp
        # Create a bare remote and a clone
        remote = self.root / "aom-remote.git"
        sp.run(["git", "init", "--bare", str(remote)], capture_output=True, check=True)
        seed = self.root / "aom-seed"
        make_repo(seed, {"CMakeLists.txt": "cmake_minimum_required(VERSION 3.12)\nadd_library(aom_rtcd OBJECT foo.c)\n"})
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        checkout = self.subprojects / "aom-cmake"
        sp.run(["git", "clone", str(remote), str(checkout)], capture_output=True, check=True)
        git(checkout, "config", "user.email", "test@example.com")
        git(checkout, "config", "user.name", "Test")

        # Apply the script-owned patch (makes the tree dirty)
        cmake = checkout / "CMakeLists.txt"
        patched = patch_aom_rtcd_order(cmake.read_text(encoding="utf-8"))
        cmake.write_text(patched, encoding="utf-8", newline="\n")

        # Upstream moves ahead
        (seed / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.12)\nadd_library(aom_rtcd OBJECT foo.c)\n# upstream v2\n",
            encoding="utf-8", newline="\n",
        )
        git(seed, "add", "-A")
        git(seed, "commit", "-m", "upstream v2")
        git(seed, "push", "origin", "master")

        # Set upstream tracking on the clone
        git(checkout, "fetch", "origin")
        git(checkout, "branch", "--set-upstream-to=origin/master", "master")

        # Call the REAL refresh_subprojects()
        mock = self._setup_builder_with_mock()
        self.b["refresh_subprojects"]()

        # Verify: the checkout was fast-forwarded (script patches reverted,
        # merge succeeded). The working tree CMakeLists.txt should now be
        # the upstream v2 content (patches were reverted before merge).
        content = cmake.read_text(encoding="utf-8")
        self.assertIn("upstream v2", content)
        # The script-owned patch was reverted (not present after merge)
        self.assertNotIn("mpv build-release: order AOM RTCD", content)

    def test_manual_dirty_refuses_update(self):
        """Manual edit in a non-script-owned file refuses the update."""
        import subprocess as sp
        remote = self.root / "aom2-remote.git"
        sp.run(["git", "init", "--bare", str(remote)], capture_output=True, check=True)
        seed = self.root / "aom2-seed"
        make_repo(seed, {"CMakeLists.txt": "cmake\n", "other.txt": "original\n"})
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        checkout = self.subprojects / "aom-cmake"
        sp.run(["git", "clone", str(remote), str(checkout)], capture_output=True, check=True)
        git(checkout, "config", "user.email", "test@example.com")
        git(checkout, "config", "user.name", "Test")

        # Manual edit to a NON-script-owned file
        (checkout / "other.txt").write_text("manual edit\n", encoding="utf-8")

        # Upstream moves ahead
        (seed / "CMakeLists.txt").write_text("cmake\n# v2\n", encoding="utf-8", newline="\n")
        git(seed, "add", "-A")
        git(seed, "commit", "-m", "v2")
        git(seed, "push", "origin", "master")
        git(checkout, "fetch", "origin")
        git(checkout, "branch", "--set-upstream-to=origin/master", "master")

        head_before = git(checkout, "rev-parse", "HEAD").stdout.strip()
        mock = self._setup_builder_with_mock()
        self.b["refresh_subprojects"]()
        head_after = git(checkout, "rev-parse", "HEAD").stdout.strip()

        # HEAD must be unchanged (update refused)
        self.assertEqual(head_before, head_after)
        # Manual edit must be preserved
        self.assertIn("manual edit", (checkout / "other.txt").read_text(encoding="utf-8"))

    def test_submodule_failure_aborts(self):
        """submodule update failure raises RuntimeError from refresh."""
        import subprocess as sp
        remote = self.root / "sub-remote.git"
        sp.run(["git", "init", "--bare", str(remote)], capture_output=True, check=True)
        seed = self.root / "sub-seed"
        make_repo(seed, {"CMakeLists.txt": "cmake\n", ".gitmodules": "[submodule \"x\"]\n\tpath = x\n\turl = ./nonexistent\n"})
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        checkout = self.subprojects / "aom-cmake"
        sp.run(["git", "clone", str(remote), str(checkout)], capture_output=True, check=True)
        git(checkout, "config", "user.email", "test@example.com")
        git(checkout, "config", "user.name", "Test")
        git(checkout, "fetch", "origin")
        git(checkout, "branch", "--set-upstream-to=origin/master", "master")

        # Mock submodule update to fail
        def fail_submodule(args, cwd):
            if "submodule" in " ".join(str(a) for a in args):
                return make_completed(returncode=1, stderr="submodule failed")
            import subprocess as sp2
            return sp2.run(args, cwd=cwd, capture_output=True, text=True)

        mock = self._setup_builder_with_mock(
            {"submodule": fail_submodule}
        )
        # The checkout is up-to-date (behind=0), so sync_submodules is called
        # on the up-to-date path. It should raise.
        with self.assertRaises(RuntimeError) as ctx:
            self.b["refresh_subprojects"]()
        self.assertIn("submodule", str(ctx.exception).lower())


class MesonSetupWarningProduction(ProductionTestBase):
    """Production tests calling meson_setup() warning path with mocked run."""

    def _call_meson_setup_warning(self, ninja_command, new_cc):
        """Set up build.ninja + coredata.dat and call meson_setup with mock."""
        import subprocess as sp
        (self.build_dir / "meson-private").mkdir(parents=True, exist_ok=True)
        (self.build_dir / "meson-private" / "coredata.dat").write_text("x")
        (self.build_dir / "build.ninja").write_text(
            f"rule c_COMPILER\n command = {ninja_command}\n deps = msvc\n",
            encoding="utf-8", newline="\n",
        )
        # Mock run() to prevent actual meson invocation
        real_run = self.b["run"]
        calls = []
        def mock_run(args, env=None, cwd=None, check=True, stream=True):
            calls.append(list(args))
            return make_completed(returncode=0)
        for fn_name in ("meson_setup", "_cached_compiler_from_ninja"):
            fn = self.b.get(fn_name)
            if fn:
                fn.__globals__["run"] = mock_run
        # Capture log output
        logs = []
        real_log = self.b["log"]
        def mock_log(msg):
            logs.append(msg)
        for fn_name in ("meson_setup", "_cached_compiler_from_ninja"):
            fn = self.b.get(fn_name)
            if fn:
                fn.__globals__["log"] = mock_log
        env = {"CC": new_cc}
        self.b["meson_setup"](env, self.subprojects / "amf-headers", "debugoptimized", 8)
        return logs

    def test_unchanged_launcher_no_warning(self):
        """Same compiler in build.ninja and CC: no warning."""
        logs = self._call_meson_setup_warning(
            '"clang-cl" $ARGS /Fo$out "/c" $in',
            "clang-cl",
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(warnings, [], f"unexpected warnings: {warnings}")

    def test_changed_launcher_warns(self):
        """ccache added to CC but not in build.ninja: warning fires."""
        logs = self._call_meson_setup_warning(
            '"clang-cl" $ARGS /Fo$out "/c" $in',
            "C:\\tools\\ccache.exe clang-cl",
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(len(warnings), 1)
        self.assertIn("ccache", warnings[0])

    def test_spaced_ccache_path_same_no_warning(self):
        """Spaced ccache path in both: parsed as one token, no false warning."""
        logs = self._call_meson_setup_warning(
            '"C:\\Program Files\\ccache\\ccache.exe" "clang-cl" $ARGS /Fo$out "/c" $in',
            '"C:\\Program Files\\ccache\\ccache.exe" clang-cl',
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(warnings, [], f"false positive on spaced path: {warnings}")

    def test_spaced_ccache_path_different_warns(self):
        """Different spaced ccache path: warning fires correctly."""
        logs = self._call_meson_setup_warning(
            '"C:\\Program Files\\ccache\\ccache.exe" "clang-cl" $ARGS /Fo$out "/c" $in',
            '"D:\\Other Path\\ccache.exe" clang-cl',
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(len(warnings), 1)

    def test_spaced_path_new_ccache_warns(self):
        """Spaced ccache path newly added (not in build.ninja): warns."""
        logs = self._call_meson_setup_warning(
            '"clang-cl" $ARGS /Fo$out "/c" $in',
            '"C:\\Program Files\\ccache\\ccache.exe" clang-cl',
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(len(warnings), 1)
        self.assertIn("ccache", warnings[0])

    def test_ccache_removed_warns(self):
        """Cached has ccache, new CC is plain clang-cl: must warn (bidirectional)."""
        logs = self._call_meson_setup_warning(
            '"C:\\tools\\ccache.exe" "clang-cl" $ARGS /Fo$out "/c" $in',
            "clang-cl",
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(len(warnings), 1,
                         "removing ccache must warn (bidirectional comparison)")

    def test_ccache_added_warns(self):
        """Cached is plain clang-cl, new CC has ccache: must warn."""
        logs = self._call_meson_setup_warning(
            '"clang-cl" $ARGS /Fo$out "/c" $in',
            "C:\\tools\\ccache.exe clang-cl",
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(len(warnings), 1)

    def test_identical_spaced_path_no_warning(self):
        """Same spaced ccache path on both sides: no warning."""
        logs = self._call_meson_setup_warning(
            '"C:\\Program Files\\ccache\\ccache.exe" "clang-cl" $ARGS /Fo$out "/c" $in',
            '"C:\\Program Files\\ccache\\ccache.exe" clang-cl',
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(warnings, [], f"false positive: {warnings}")

    def test_different_spaced_path_warns(self):
        """Different spaced ccache paths: warns."""
        logs = self._call_meson_setup_warning(
            '"C:\\Program Files\\ccache\\ccache.exe" "clang-cl" $ARGS /Fo$out "/c" $in',
            '"D:\\Other Path\\ccache.exe" clang-cl',
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(len(warnings), 1)

    def test_spaced_ccache_removed_warns(self):
        """Cached has spaced ccache, new CC is plain: must warn."""
        logs = self._call_meson_setup_warning(
            '"C:\\Program Files\\ccache\\ccache.exe" "clang-cl" $ARGS /Fo$out "/c" $in',
            "clang-cl",
        )
        warnings = [l for l in logs if "warning" in l.lower()]
        self.assertEqual(len(warnings), 1,
                         "removing spaced ccache must warn")


class FfmpegRecoveryProduction(ProductionTestBase):
    """Production tests for check_ffmpeg_revision_current() recovery paths."""

    def _set_pin(self, pin):
        self.b["check_ffmpeg_revision_current"].__globals__["FFMPEG_REVISION"] = pin

    def test_clean_stale_checkout_recovers(self):
        """Clean checkout behind the pin: fetch + checkout succeeds."""
        import subprocess as sp
        remote = self.root / "ff-remote.git"
        sp.run(["git", "init", "--bare", str(remote)], capture_output=True, check=True)
        seed = self.root / "ff-seed"
        make_repo(seed, {"meson.build": "project()\n"})
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        old_head = git(seed, "rev-parse", "HEAD").stdout.strip()
        # Upstream moves ahead
        (seed / "meson.build").write_text("project()\n# v2\n", encoding="utf-8", newline="\n")
        git(seed, "add", "-A")
        git(seed, "commit", "-m", "v2")
        git(seed, "push", "origin", "master")
        new_head = git(seed, "rev-parse", "HEAD").stdout.strip()
        # Clone at the old head
        checkout = self.subprojects / "ffmpeg"
        sp.run(["git", "clone", str(remote), str(checkout)], capture_output=True, check=True)
        git(checkout, "checkout", old_head)
        # Pin to the new head
        self._set_pin(new_head)
        # Should recover without raising
        self.b["check_ffmpeg_revision_current"]()
        # Verify HEAD is now at the pin
        actual = git(checkout, "rev-parse", "HEAD").stdout.strip()
        self.assertEqual(actual, new_head)

    def test_clean_checkout_with_local_commits_refuses(self):
        """Clean tree but local commits exist: refuses before checkout."""
        import subprocess as sp
        remote = self.root / "ff2-remote.git"
        sp.run(["git", "init", "--bare", str(remote)], capture_output=True, check=True)
        seed = self.root / "ff2-seed"
        make_repo(seed, {"meson.build": "project()\n"})
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        old_head = git(seed, "rev-parse", "HEAD").stdout.strip()
        checkout = self.subprojects / "ffmpeg"
        sp.run(["git", "clone", str(remote), str(checkout)], capture_output=True, check=True)
        git(checkout, "config", "user.email", "test@example.com")
        git(checkout, "config", "user.name", "Test")
        # Add a local commit
        (checkout / "local.txt").write_text("local\n", encoding="utf-8")
        git(checkout, "add", "local.txt")
        git(checkout, "commit", "-m", "local commit")
        # Pin to the old head (which is an ancestor of HEAD)
        self._set_pin(old_head)
        with self.assertRaises(RuntimeError) as ctx:
            self.b["check_ffmpeg_revision_current"]()
        self.assertIn("local commit", str(ctx.exception).lower())
        # HEAD must be unchanged
        actual = git(checkout, "rev-parse", "HEAD").stdout.strip()
        self.assertNotEqual(actual, old_head)

    def test_diverged_checkout_refuses(self):
        """Diverged history (neither ancestor): refuses."""
        import subprocess as sp
        remote = self.root / "ff3-remote.git"
        sp.run(["git", "init", "--bare", str(remote)], capture_output=True, check=True)
        seed = self.root / "ff3-seed"
        make_repo(seed, {"meson.build": "project()\n"})
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        base_head = git(seed, "rev-parse", "HEAD").stdout.strip()
        checkout = self.subprojects / "ffmpeg"
        sp.run(["git", "clone", str(remote), str(checkout)], capture_output=True, check=True)
        git(checkout, "config", "user.email", "test@example.com")
        git(checkout, "config", "user.name", "Test")
        # Diverge: local commit on the checkout
        (checkout / "local.txt").write_text("local\n", encoding="utf-8")
        git(checkout, "add", "local.txt")
        git(checkout, "commit", "-m", "local")
        local_head = git(checkout, "rev-parse", "HEAD").stdout.strip()
        # Diverge: different commit on the seed
        (seed / "other.txt").write_text("other\n", encoding="utf-8")
        git(seed, "add", "other.txt")
        git(seed, "commit", "-m", "other")
        git(seed, "push", "origin", "master")
        other_head = git(seed, "rev-parse", "HEAD").stdout.strip()
        # Pin to other_head (diverged from local_head)
        self._set_pin(other_head)
        with self.assertRaises(RuntimeError) as ctx:
            self.b["check_ffmpeg_revision_current"]()
        msg = str(ctx.exception).lower()
        self.assertTrue("local commit" in msg or "diverged" in msg)
        # HEAD must be unchanged
        actual = git(checkout, "rev-parse", "HEAD").stdout.strip()
        self.assertEqual(actual, local_head)


class MainSkipBuildProduction(ProductionTestBase):
    """Production tests for main() --skip-setup/--skip-build manifest handling."""

    def test_skip_build_preserves_existing_manifest(self):
        """--skip-build must not overwrite an existing build-inputs.txt."""
        (self.root / "MPV_VERSION").write_text("0.0.0-test\n", encoding="utf-8")
        existing = "previous manifest content\n"
        (self.build_dir / "build-inputs.txt").write_text(existing, encoding="utf-8")

        # Mock run() to prevent actual tool invocation
        real_run = self.b["run"]
        def mock_run(args, env=None, cwd=None, check=True, stream=True):
            return make_completed(returncode=0, stdout="")
        for fn_name in ("main", "prepare_environment", "verify",
                        "record_build_inputs", "package"):
            fn = self.b.get(fn_name)
            if fn:
                fn.__globals__["run"] = mock_run
        # Mock prepare_environment to avoid toolchain detection
        def mock_prepare(no_ccache=False):
            return {}, self.root
        self.b["main"].__globals__["prepare_environment"] = mock_prepare
        # Mock verify to avoid binary checks
        self.b["main"].__globals__["verify"] = lambda env: None
        # Track whether record_build_inputs was called
        called = []
        real_rbi = self.b["record_build_inputs"]
        def tracking_rbi():
            called.append(True)
            return real_rbi()
        self.b["main"].__globals__["record_build_inputs"] = tracking_rbi
        # Mock sys.argv
        import sys
        old_argv = sys.argv
        sys.argv = ["build-release.py", "--skip-build", "--skip-setup", "--no-package"]
        try:
            self.b["main"]()
        finally:
            sys.argv = old_argv
        # record_build_inputs must NOT have been called
        self.assertEqual(called, [], "record_build_inputs must not be called on --skip-build")
        # Manifest must be unchanged
        content = (self.build_dir / "build-inputs.txt").read_text(encoding="utf-8")
        self.assertEqual(content, existing)


class AmfHeadersProduction(ProductionTestBase):
    """The AMF headers are the one input that is not fetched through git."""

    def setUp(self):
        super().setUp()
        self.g = self.b["download_amf_headers"].__globals__
        self.tools = self.root / ".tools"
        self.g.update(ROOT=self.root, SUBPROJECTS=self.subprojects,
                      TOOLS_DIR=self.tools)
        self.archive = self.tools / f"AMF-headers-v{self.g['AMF_VERSION']}.tar.gz"
        self.payload = self.make_archive("AMF/core/Version.h")

    def make_archive(self, name: str) -> bytes:
        out = io.BytesIO()
        with tarfile.open(fileobj=out, mode="w:gz") as tar:
            data = b"// header\n"
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        return out.getvalue()

    def serve(self, payload: bytes, expected: bytes) -> None:
        self.g["AMF_SHA256"] = hashlib.sha256(expected).hexdigest()

        def urlretrieve(url, target):
            Path(target).write_bytes(payload)

        patcher = unittest.mock.patch.object(
            self.g["urllib"].request, "urlretrieve", urlretrieve)
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_verified_download_is_extracted_and_cached(self):
        self.serve(self.payload, self.payload)
        path = self.b["download_amf_headers"]()
        self.assertTrue((path / "AMF" / "core" / "Version.h").is_file())
        self.assertEqual(self.archive.read_bytes(), self.payload)

    def test_tampered_download_is_neither_extracted_nor_cached(self):
        self.serve(self.payload + b"x", self.payload)
        with self.assertRaisesRegex(RuntimeError, "SHA-256"):
            self.b["download_amf_headers"]()
        self.assertFalse(self.archive.exists())
        self.assertFalse((self.subprojects / "amf-headers").exists())

    def test_tampered_cache_is_refused(self):
        self.serve(self.payload, self.payload)
        self.tools.mkdir()
        self.archive.write_bytes(self.payload[:-1])
        with self.assertRaisesRegex(RuntimeError, "SHA-256"):
            self.b["download_amf_headers"]()

    def test_archive_without_headers_is_an_error(self):
        other = self.make_archive("README")
        self.serve(other, other)
        with self.assertRaisesRegex(RuntimeError, "no AMF/ header directory"):
            self.b["download_amf_headers"]()


class ReleasePackagingProduction(ProductionTestBase):
    """package(release=True) emits exactly the assets TOOLS/publish-release.sh uploads.

    The local release is the default producer, so its packaging has to match
    the workflow's "Package Windows release" file set and asset names; the
    publisher takes dist/mpv-windows-x86_64.zip and dist/d3d12-acceptance.json
    verbatim.
    """

    def setUp(self):
        super().setUp()
        g = self.b["package"].__globals__
        g["ROOT"] = self.root
        g["BUILD_DIR"] = self.build_dir
        g["DIST_DIR"] = self.dist_dir
        (self.root / "MPV_VERSION").write_text("0.0.0-test\n", encoding="utf-8")
        for name in ("mpv.exe", "mpv.com"):
            (self.build_dir / name).write_bytes(b"MZ")
        (self.build_dir / "build-inputs.txt").write_text("revisions\n", encoding="utf-8")
        (self.build_dir / "d3d12-acceptance.json").write_text("{}\n", encoding="utf-8")
        etc = self.root / "etc"
        etc.mkdir()
        (etc / "mpv-d3d12.conf").write_text("conf\n", encoding="utf-8")
        (etc / "input-d3d12.conf").write_text("keys\n", encoding="utf-8")
        for name in ("LICENSE.GPL", "LICENSE.GPL3", "LICENSE.LGPL",
                     "THIRD-PARTY-NOTICES.md"):
            (self.root / name).write_text("legal\n", encoding="utf-8")

    def test_release_assets_use_the_published_names_and_file_set(self):
        archive = self.b["package"](release=True)
        self.assertEqual(archive.name, "mpv-windows-x86_64.zip")
        self.assertTrue((self.dist_dir / "d3d12-acceptance.json").is_file())
        names = sorted(zipfile.ZipFile(archive).namelist())
        self.assertEqual(names, sorted([
            "mpv.exe", "mpv.com", "mpv/mpv.conf", "mpv/input.conf",
            "LICENSE.GPL", "LICENSE.GPL3", "LICENSE.LGPL",
            "THIRD-PARTY-NOTICES.md", "build-inputs.txt",
        ]))

    def test_leftover_files_are_neither_archived_nor_deleted(self):
        # Packaging the same version twice reuses the folder, and someone may
        # have run mpv from it in the meantime.
        self.b["package"](release=True)
        folder = self.dist_dir / "mpv-windows-x86_64-v0.0.0-test"
        leftovers = [folder / "mpv-old.bat", folder / "mpv" / "history.log",
                     folder / "perfprofiling" / "frames.tsv"]
        for path in leftovers:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("private\n", encoding="utf-8")
        archive = self.b["package"](release=True)
        names = zipfile.ZipFile(archive).namelist()
        self.assertEqual(len(names), 9, names)
        for path in leftovers:
            self.assertNotIn(path.relative_to(folder).as_posix(), names)
            self.assertTrue(path.is_file())

    def test_development_build_keeps_the_dated_name(self):
        archive = self.b["package"]()
        self.assertRegex(archive.name, r"^mpv-windows-x86_64-v0\.0\.0-test-merge\.\d{8}\.")
        self.assertFalse((self.dist_dir / "d3d12-acceptance.json").exists())

    def test_release_refuses_without_the_acceptance_report(self):
        (self.build_dir / "d3d12-acceptance.json").unlink()
        with self.assertRaises(SystemExit) as caught:
            self.b["package"](release=True)
        self.assertIn("acceptance report", str(caught.exception))


class ReleaseGateProduction(ProductionTestBase):
    """Production tests for release_tag(), the tag gate of a local release.

    That gate used to live in the workflow's preflight job only. Releases are
    now built locally, so the check has to hold here: a build from an untagged
    or dirty tree bakes a `git describe` string that is not the release version
    into mpv.exe, and no release-note edit can repair that afterwards.
    """

    def setUp(self):
        super().setUp()
        self.b["release_tag"].__globals__["ROOT"] = self.root

    def tagged_repo(self, version="0.0.0-test", tag="v0.0.0-test"):
        make_repo(self.root, {"MPV_VERSION": f"{version}\n", "CHANGELOG.md": "# Changelog\n"})
        if tag:
            result = git(self.root, "tag", "-a", tag, "-m", f"Release {version}")
            self.assertEqual(result.returncode, 0, result.stderr)
        return self.b["release_tag"]

    def test_clean_tagged_head_passes(self):
        release_tag = self.tagged_repo()
        self.assertEqual(release_tag(), "v0.0.0-test")

    def test_untagged_head_refuses_with_instructions(self):
        release_tag = self.tagged_repo(tag=None)
        with self.assertRaises(SystemExit) as caught:
            release_tag()
        message = str(caught.exception)
        self.assertIn("not tagged v0.0.0-test", message)
        self.assertIn("git tag -a v0.0.0-test", message)

    def test_tag_for_another_version_refuses(self):
        release_tag = self.tagged_repo(tag="v0.0.0-other")
        with self.assertRaises(SystemExit) as caught:
            release_tag()
        self.assertIn("not tagged v0.0.0-test", str(caught.exception))
        self.assertIn("v0.0.0-other", str(caught.exception))

    def test_dirty_tree_refuses(self):
        release_tag = self.tagged_repo()
        (self.root / "CHANGELOG.md").write_text("# Changelog\n\nlocal edit\n", encoding="utf-8")
        with self.assertRaises(SystemExit) as caught:
            release_tag()
        self.assertIn("uncommitted changes", str(caught.exception))

    def test_invalid_version_refuses(self):
        make_repo(self.root, {"MPV_VERSION": "0.42.0 d3d12\n"})
        with self.assertRaises(SystemExit) as caught:
            self.b["release_tag"]()
        self.assertIn("does not form a valid release tag", str(caught.exception))

    def test_release_refuses_resume_flags(self):
        """--release cannot pair existing binaries with the release tag."""
        import contextlib
        import io
        import sys
        for flag in ("--skip-build", "--skip-setup", "--no-package"):
            old_argv = sys.argv
            sys.argv = ["build-release.py", "--release", flag]
            try:
                # argparse prints usage and the error to stderr; the test cares
                # about the exit code, not the console noise.
                with contextlib.redirect_stderr(io.StringIO()):
                    with self.assertRaises(SystemExit) as caught:
                        self.b["main"]()
            finally:
                sys.argv = old_argv
            self.assertEqual(caught.exception.code, 2, flag)


class PrivatePaths(unittest.TestCase):
    HOME = Path("C:/Users/Some One")
    ROOT = HOME / "src" / "mpv"

    def setUp(self):
        self.b = fresh_builder()

    def test_report(self):
        text = json.dumps({"mpv": str(self.ROOT / "build" / "mpv.com"),
                           "log": "c:/users/some one/AppData/x.log",
                           "tail": f"path={self.ROOT}\\y", "name": "Some One"})
        text = self.b["without_local_paths"](text, self.ROOT, self.HOME)
        self.assertEqual(json.loads(text), {
            "mpv": ".\\build\\mpv.com", "log": "~/AppData/x.log",
            "tail": "path=.\\y", "name": "Some One"})

    def test_check(self):
        home = str(self.HOME)
        with tempfile.TemporaryDirectory() as tmp:
            for n, (data, bad) in enumerate((
                (b"\0nothing here\0", False),
                (b"\0" + home.encode() + b"\\.cargo\0", True),
                (b"\0" + home.replace("\\", "/").upper().encode(), True),
                (home.encode("utf-16-le"), True),
                (json.dumps(home).encode(), True),
            )):
                file = Path(tmp) / str(n)
                file.write_bytes(data)
                errors = self.b["private_path_errors"]([file], self.HOME)
                self.assertEqual(bool(errors), bad, data)


def shard_suite(suite: unittest.TestSuite, index: int,
                count: int) -> unittest.TestSuite:
    """Every count-th test, so that a new test always ends up in one shard."""
    def flatten(tests):
        for test in tests:
            if isinstance(test, unittest.TestSuite):
                yield from flatten(test)
            else:
                yield test

    ordered = sorted(flatten(suite), key=lambda test: test.id())
    return unittest.TestSuite(ordered[index::count])


class Sharding(unittest.TestCase):
    def test_shards_cover_everything_once(self):
        def load():
            return unittest.defaultTestLoader.loadTestsFromModule(
                sys.modules[__name__])

        everything = sorted(t.id() for t in shard_suite(load(), 0, 1))
        shards = [t.id() for n in range(4) for t in shard_suite(load(), n, 4)]
        self.assertEqual(sorted(shards), everything)
        self.assertGreater(len(everything), 80)


if __name__ == "__main__":
    # "INDEX/COUNT" runs a part of the tests, see test/meson.build.
    if len(sys.argv) == 2 and "/" in sys.argv[1]:
        index, count = map(int, sys.argv[1].split("/"))
        tests = unittest.defaultTestLoader.loadTestsFromModule(
            sys.modules[__name__])
        result = unittest.TextTestRunner().run(shard_suite(tests, index, count))
        sys.exit(not result.wasSuccessful())
    unittest.main()
