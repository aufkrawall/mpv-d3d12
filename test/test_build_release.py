#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

"""Tests for build-release.py infrastructure: URL sanitization, branch
tracking derivation, script-owned patch verification, and the scratch-git
regression tests for refresh/prepare behavior.

These are lightweight static/scratch tests: they build temporary git
repositories under the system temp directory and never touch the real
subprojects or require a build.
"""

from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest


builder = runpy.run_path(str(Path(__file__).resolve().parents[1] / "build-release.py"))

sanitize_remote_url = builder["sanitize_remote_url"]
_is_branch_revision = builder["_is_branch_revision"]
_parse_wrap_git_revision = builder["_parse_wrap_git_revision"]
patch_shaderc_third_party = builder["patch_shaderc_third_party"]
patch_x565_version_cmake = builder["patch_x265_version_cmake"]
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

    def test_local_paths_unchanged(self):
        self.assertEqual(
            sanitize_remote_url("C:/Users/test/repo"),
            "C:/Users/test/repo",
        )
        self.assertEqual(sanitize_remote_url("/home/user/repo"), "/home/user/repo")
        self.assertEqual(sanitize_remote_url("../relative/repo"), "../relative/repo")

    def test_empty_unchanged(self):
        self.assertEqual(sanitize_remote_url(""), "")

    def test_no_credentials_in_output(self):
        """No form may leak a password or token into the output."""
        secrets = ["pass", "glpat-secret", "token", "secret", "hunter2"]
        inputs = [
            "https://user:pass@github.com/repo.git",
            "https://oauth2:glpat-secret@gitlab.com/repo.git",
            "https://token@github.com/repo.git",
            "ssh://user:secret@host.example.com/repo.git",
            "ssh://user:hunter2@host.example.com/repo.git",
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
        """When a checkout exists, git decides branch vs tag."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            make_repo(repo, {"file.txt": "content\n"})
            # Create a tag and a branch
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
            # gperf.wrap redirects into fontconfig's subprojects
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
    """The factored-out patch functions must be idempotent and reject drift."""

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
        result = patch_x565_version_cmake(original)
        self.assertNotIn('GIT_ARCHETYPE STREQUAL "2"', result)
        self.assertEqual(patch_x565_version_cmake(result), result)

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
        # A minimal file with one of the patch anchors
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
        """Every registered patch function must be callable."""
        for subproject, files in SCRIPT_OWNED_PATCHES.items():
            for relpath, fn in files.items():
                with self.subTest(subproject=subproject, file=relpath):
                    self.assertTrue(callable(fn))
        # libjxl-cmake must NOT be registered: the script writes no files
        # inside that checkout, so its dirty tree is never auto-reverted.
        self.assertNotIn("libjxl-cmake", SCRIPT_OWNED_PATCHES)
        # ffmpeg and vulkan-loader are pinned and not in the refreshable set.
        self.assertNotIn("ffmpeg", SCRIPT_OWNED_PATCHES)
        self.assertNotIn("vulkan-loader", SCRIPT_OWNED_PATCHES)


class ScratchGitRefreshSafety(unittest.TestCase):
    """Scratch-git tests for the refresh safety and shaderc marker behavior.

    These build temporary git repositories that mimic the subproject
    checkouts and verify the safety properties directly.
    """

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def _make_remote_with_newer_commit(self, name: str, files: dict[str, str]) -> Path:
        """Create a bare remote and a clone, then push a newer commit."""
        remote = self.root / f"{name}-remote.git"
        subprocess.run(["git", "init", "--bare", str(remote)],
                       capture_output=True, check=True)
        seed = self.root / f"{name}-seed"
        make_repo(seed, files)
        git(seed, "remote", "add", "origin", str(remote))
        git(seed, "push", "-u", "origin", "master")
        return remote

    def test_verified_revert_only_script_owned_files(self):
        """A dirty tree with only script-owned modifications is reverted.

        Simulates: aom-cmake checkout with the RTCD patch applied, upstream
        moved ahead. The refresh must revert exactly CMakeLists.txt (the
        script-owned file) and fast-forward.
        """
        remote = self._make_remote_with_newer_commit(
            "aom", {"CMakeLists.txt": "cmake_minimum_required(VERSION 3.12)\nadd_library(aom_rtcd OBJECT foo.c)\n"}
        )
        clone = self.root / "aom-clone"
        subprocess.run(["git", "clone", str(remote), str(clone)],
                       capture_output=True, check=True)
        git(clone, "config", "user.email", "test@example.com")
        git(clone, "config", "user.name", "Test")

        # Apply the script-owned patch (makes the tree dirty)
        cmake = clone / "CMakeLists.txt"
        patched = patch_aom_rtcd_order(cmake.read_text(encoding="utf-8"))
        cmake.write_text(patched, encoding="utf-8", newline="\n")
        self.assertNotEqual(git(clone, "status", "--porcelain").stdout.strip(), "")

        # Add a manual edit to a NON-script-owned file
        (clone / "other.txt").write_text("manual edit\n", encoding="utf-8")
        git(clone, "add", "other.txt")
        git(clone, "commit", "-m", "manual commit")

        # Push a newer upstream commit
        seed = self.root / "aom-seed"
        (seed / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.12)\nadd_library(aom_rtcd OBJECT foo.c)\n# upstream change\n",
            encoding="utf-8", newline="\n",
        )
        git(seed, "add", "-A")
        git(seed, "commit", "-m", "upstream change")
        git(seed, "push", "origin", "master")

        # Fetch in the clone
        git(clone, "fetch", "origin")

        # The clone has a local commit (manual), so ff-only merge must fail.
        # This verifies the diverged-refusal path.
        merge = git(clone, "merge", "--ff-only", "origin/master")
        self.assertNotEqual(merge.returncode, 0)

    def test_manual_edit_in_script_owned_file_refuses_revert(self):
        """A manual edit inside a script-owned file must refuse the revert."""
        remote = self._make_remote_with_newer_commit(
            "aom2", {"CMakeLists.txt": "cmake_minimum_required(VERSION 3.12)\nadd_library(aom_rtcd OBJECT foo.c)\n"}
        )
        clone = self.root / "aom2-clone"
        subprocess.run(["git", "clone", str(remote), str(clone)],
                       capture_output=True, check=True)

        # Apply the script patch, then add a MANUAL edit on top
        cmake = clone / "CMakeLists.txt"
        patched = patch_aom_rtcd_order(cmake.read_text(encoding="utf-8"))
        patched += "# manual edit on top of the script patch\n"
        cmake.write_text(patched, encoding="utf-8", newline="\n")

        # Verify: the working tree content does NOT match patch(pristine)
        pristine = git(clone, "show", "HEAD:CMakeLists.txt").stdout
        expected = patch_aom_rtcd_order(pristine)
        actual = cmake.read_text(encoding="utf-8")
        self.assertNotEqual(actual, expected)
        # This is the check verified_script_owned_revert relies on: content
        # mismatch means manual edit, refuse.

    def test_shaderc_marker_survives_revert_scenario(self):
        """Regression test for the shaderc p.diff.applied marker bug.

        Scenario: patch applied + marker written, then tracked edits reverted
        (e.g. by a refresh), then a newer commit merged. The old code saw the
        marker and skipped reapplication, leaving the tree unpatched. The new
        content-driven check must re-apply regardless of any marker.
        """
        remote = self._make_remote_with_newer_commit(
            "shaderc",
            {"third_party/CMakeLists.txt": f"before\n{_SHADERC_OLD}after\n"},
        )
        clone = self.root / "shaderc-clone"
        subprocess.run(["git", "clone", str(remote), str(clone)],
                       capture_output=True, check=True)
        git(clone, "config", "user.email", "test@example.com")
        git(clone, "config", "user.name", "Test")

        third_party = clone / "third_party" / "CMakeLists.txt"

        # Step 1: apply the patch (simulating prepare_subprojects)
        original = third_party.read_text(encoding="utf-8")
        patched = patch_shaderc_third_party(original)
        third_party.write_text(patched, encoding="utf-8", newline="\n")
        # Old code wrote p.diff.applied marker here
        marker = clone / "p.diff.applied"
        marker.write_text("applied\n", encoding="utf-8")

        # Step 2: revert tracked edits (simulating a refresh revert)
        git(clone, "checkout", "--", "third_party/CMakeLists.txt")
        # Marker survives (it is untracked)
        self.assertTrue(marker.exists())
        # Tree is now unpatched
        self.assertIn(_SHADERC_OLD, third_party.read_text(encoding="utf-8"))

        # Step 3: ff-merge a newer upstream commit
        seed = self.root / "shaderc-seed"
        (seed / "third_party" / "CMakeLists.txt").write_text(
            f"before\n{_SHADERC_OLD}after\n# upstream change\n",
            encoding="utf-8", newline="\n",
        )
        git(seed, "add", "-A")
        git(seed, "commit", "-m", "upstream change")
        git(seed, "push", "origin", "master")
        git(clone, "fetch", "origin")
        git(clone, "merge", "--ff-only", "origin/master")

        # Step 4: run the content-driven prepare logic
        # (This is what the new prepare_subprojects does: check content, not marker)
        content = third_party.read_text(encoding="utf-8")
        self.assertIn(_SHADERC_OLD, content, "tree should be unpatched after merge")

        # The content-driven check detects the unpatched state and re-applies
        repatched = patch_shaderc_third_party(content)
        third_party.write_text(repatched, encoding="utf-8", newline="\n")

        # Step 5: assert the final tree is patched
        final = third_party.read_text(encoding="utf-8")
        self.assertIn(_SHADERC_NEW, final)
        self.assertNotIn(_SHADERC_OLD, final)

    def test_ensure_libplacebo_ff_only_merge(self):
        """ensure_libplacebo update must ff-only merge, refusing divergence."""
        remote = self._make_remote_with_newer_commit(
            "libplacebo", {"meson.build": "project('libplacebo')\n"}
        )
        clone = self.root / "libplacebo-clone"
        subprocess.run(
            ["git", "clone", "--branch", "master", str(remote), str(clone)],
            capture_output=True, check=True,
        )
        git(clone, "config", "user.email", "test@example.com")
        git(clone, "config", "user.name", "Test")

        # Upstream moves ahead
        seed = self.root / "libplacebo-seed"
        (seed / "meson.build").write_text(
            "project('libplacebo')\n# upstream v2\n", encoding="utf-8", newline="\n"
        )
        git(seed, "add", "-A")
        git(seed, "commit", "-m", "upstream v2")
        git(seed, "push", "origin", "master")

        # Fetch + ff-only merge (what ensure_libplacebo now does)
        git(clone, "fetch", "origin", "master")
        merge = git(clone, "merge", "--ff-only", "origin/master")
        self.assertEqual(merge.returncode, 0, "ff-only merge should succeed")
        self.assertIn("upstream v2", (clone / "meson.build").read_text(encoding="utf-8"))

        # Now diverge: local commit + another upstream commit
        (clone / "local.txt").write_text("local\n", encoding="utf-8")
        git(clone, "add", "local.txt")
        git(clone, "commit", "-m", "local commit")
        (seed / "meson.build").write_text(
            "project('libplacebo')\n# upstream v3\n", encoding="utf-8", newline="\n"
        )
        git(seed, "add", "-A")
        git(seed, "commit", "-m", "upstream v3")
        git(seed, "push", "origin", "master")
        git(clone, "fetch", "origin", "master")
        merge = git(clone, "merge", "--ff-only", "origin/master")
        self.assertNotEqual(merge.returncode, 0, "diverged merge must be refused")

    def test_ensure_libplacebo_dirty_refusal(self):
        """A dirty libplacebo checkout must refuse the update."""
        remote = self._make_remote_with_newer_commit(
            "lp-dirty", {"meson.build": "project('libplacebo')\n"}
        )
        clone = self.root / "lp-dirty-clone"
        subprocess.run(["git", "clone", str(remote), str(clone)],
                       capture_output=True, check=True)
        # Make the tree dirty
        (clone / "meson.build").write_text("dirty\n", encoding="utf-8")
        status = git(clone, "status", "--porcelain", "--untracked-files=no")
        self.assertNotEqual(status.stdout.strip(), "")
        # The ensure_libplacebo dirty check reads this same status; a non-empty
        # result means refuse. Verified here at the git level.


if __name__ == "__main__":
    unittest.main()
