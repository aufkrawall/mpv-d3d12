#!/usr/bin/env python3
"""Scratch-repository tests for TOOLS/subproject-git.py.

The helper manages the independent checkouts under subprojects/, so its failure
modes are tested against throwaway repositories in a temp dir - never against
the real checkouts. The module globals ROOT/SUBPROJECTS/MIRRORS are pointed at
the scratch tree for the duration of each test, and every test asserts the
patch took effect before calling anything that walks checkouts().

Covered regressions:
  * an unterminated scratch block in .git/info/exclude is refused instead of
    silently dropping the content after BLOCK_START, and the refusal is
    mutation-free (no mirror, remote, config or push-URL changes) in both
    guard and push,
  * a detached-HEAD push is refused before guard() mutates remotes/config or
    creates the mirror,
  * fetch skips the push-only mirror remote,
  * status surfaces non-origin push URLs for every checkout, labeled
    own-fork/guarded (the push-only mirror remote is skipped),
  * update checks the submodule sync/update return codes,
  * exclude writes are atomic (no temp siblings left behind).
"""

import argparse
import contextlib
import importlib.util
import io
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SPEC = importlib.util.spec_from_file_location("subproject_git", ROOT / "TOOLS" / "subproject-git.py")
sg = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(sg)

FAILURES = []


def check(name, condition, detail=""):
    if condition:
        print(f"ok: {name}")
    else:
        print(f"FAIL: {name} {detail}")
        FAILURES.append(name)


def git(cwd, *args):
    proc = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise AssertionError(f"git {' '.join(args)} failed in {cwd}: {proc.stderr.strip()}")
    return proc.stdout.strip()


def git_quiet(cwd, *args):
    """git output, or "" when the command fails (e.g. unset config key)."""
    proc = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    return proc.stdout.strip() if proc.returncode == 0 else ""


def make_repo(path):
    """A committed repo with a local identity, on branch main."""
    path.mkdir(parents=True, exist_ok=True)
    git(path, "init", "-q", "-b", "main")
    git(path, "config", "user.email", "scratch@example.invalid")
    git(path, "config", "user.name", "Scratch Test")
    (path / "file.txt").write_text("one\n", encoding="utf-8")
    git(path, "add", "file.txt")
    git(path, "commit", "-q", "-m", "one")


def make_bare(root, name):
    """A bare repository with one commit on main."""
    bare = root / name
    git(root, "init", "-q", "--bare", str(bare))
    git(bare, "symbolic-ref", "HEAD", "refs/heads/main")
    seed = root / f"{name}.seed"
    make_repo(seed)
    git(seed, "remote", "add", "origin", str(bare))
    git(seed, "push", "-q", "origin", "main")
    return bare


def make_clone(bare, dest):
    dest.parent.mkdir(parents=True, exist_ok=True)
    git(dest.parent, "clone", "-q", str(bare), str(dest))
    git(dest, "config", "user.email", "scratch@example.invalid")
    git(dest, "config", "user.name", "Scratch Test")
    return dest


def patch_globals(tmp, subprojects):
    """Point the module at the scratch tree; assert the patch took effect."""
    sg.ROOT = tmp
    sg.SUBPROJECTS = subprojects
    sg.MIRRORS = subprojects / ".local-forks"
    assert sg.SUBPROJECTS.is_relative_to(tmp), "refusing to run against real checkouts"
    assert sg.SUBPROJECTS != ROOT / "subprojects", "refusing to run against real checkouts"


def run_captured(func, *args):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        status = func(*args)
    return status, out.getvalue()


def test_exclude_orphan_refused(tmp):
    repo = tmp / "checkout"
    make_repo(repo)
    exclude = repo / ".git" / "info" / "exclude"
    exclude.parent.mkdir(parents=True, exist_ok=True)
    orphan = "keep-me\n" + sg.BLOCK_START + "\n.star\nsentinel-after\n"
    exclude.write_text(orphan, encoding="utf-8", newline="\n")
    message = sg.exclude_scratch(repo)
    check("orphan block refused", message.startswith("refused:"), message)
    check("orphan content preserved", exclude.read_text(encoding="utf-8") == orphan)


def test_exclude_rewrite_preserves_surroundings(tmp):
    repo = tmp / "checkout"
    make_repo(repo)
    exclude = repo / ".git" / "info" / "exclude"
    exclude.parent.mkdir(parents=True, exist_ok=True)
    exclude.write_text(
        "before\n" + sg.BLOCK_START + "\nold-pattern\n" + sg.BLOCK_END + "\nafter\n",
        encoding="utf-8", newline="\n")
    message = sg.exclude_scratch(repo)
    text = exclude.read_text(encoding="utf-8")
    check("rewrite reported", "excluded" in message, message)
    check("head preserved", text.startswith("before\n"), repr(text[:40]))
    check("tail preserved", text.rstrip().endswith("after"), repr(text[-40:]))
    check("old pattern replaced", "old-pattern" not in text)
    check("markers present", sg.BLOCK_START in text and sg.BLOCK_END in text)
    again = sg.exclude_scratch(repo)
    check("second run is a no-op", again == "artifacts already excluded", again)
    check("atomic write leaves no temp siblings",
          list(exclude.parent.glob("*.tmp")) == [], str(list(exclude.parent.glob("*.tmp"))))


def test_guard_propagates_refusal(tmp):
    subprojects = tmp / "subprojects"
    bare = make_bare(tmp, "up.git")
    target = make_clone(bare, subprojects / "libass")
    exclude = target / ".git" / "info" / "exclude"
    exclude.parent.mkdir(parents=True, exist_ok=True)
    exclude.write_text(sg.BLOCK_START + "\norphan\n", encoding="utf-8", newline="\n")
    patch_globals(tmp, subprojects)
    status, out = run_captured(sg.cmd_guard, argparse.Namespace())
    check("guard exits non-zero on refusal", status == 1, out)
    check("guard reports the refusal", "refused:" in out, out)
    # The refusal must be mutation-free: guard() never ran.
    check("refusal creates no mirror", not (sg.MIRRORS / "libass.git").exists())
    check("refusal adds no mirror remote", "mirror" not in git(target, "remote").split())
    check("refusal leaves origin push URL untouched",
          git(target, "remote", "get-url", "--push", "origin") == str(bare))
    check("refusal sets no pull.rebase config",
          git_quiet(target, "config", "--local", "pull.rebase") == "")


def test_push_detached_refused_before_guard(tmp):
    subprojects = tmp / "subprojects"
    bare = make_bare(tmp, "up.git")
    target = make_clone(bare, subprojects / "libass")
    git(target, "checkout", "-q", "--detach", "HEAD")
    patch_globals(tmp, subprojects)
    status, out = run_captured(sg.cmd_push, argparse.Namespace(name=None))
    check("detached push refused", status == 1 and "refused: detached HEAD" in out, out)
    check("no mirror created", not (sg.MIRRORS / "libass.git").exists())
    check("no mirror remote added", "mirror" not in git(target, "remote").split())
    check("origin push URL untouched", git(target, "remote", "get-url", "--push", "origin") == str(bare))


def test_push_refuses_orphan_before_guard(tmp):
    subprojects = tmp / "subprojects"
    bare = make_bare(tmp, "up.git")
    target = make_clone(bare, subprojects / "libass")
    exclude = target / ".git" / "info" / "exclude"
    exclude.parent.mkdir(parents=True, exist_ok=True)
    exclude.write_text(sg.BLOCK_START + "\norphan\n", encoding="utf-8", newline="\n")
    patch_globals(tmp, subprojects)
    status, out = run_captured(sg.cmd_push, argparse.Namespace(name=None))
    check("push refuses on orphaned exclude block", status == 1 and "refused:" in out, out)
    check("push refusal creates no mirror", not (sg.MIRRORS / "libass.git").exists())
    check("push refusal adds no mirror remote", "mirror" not in git(target, "remote").split())
    check("push refusal leaves origin push URL untouched",
          git(target, "remote", "get-url", "--push", "origin") == str(bare))
    check("push refusal sets no pull.rebase config",
          git_quiet(target, "config", "--local", "pull.rebase") == "")


def test_push_lands_in_mirror(tmp):
    subprojects = tmp / "subprojects"
    bare = make_bare(tmp, "up.git")
    target = make_clone(bare, subprojects / "libass")
    patch_globals(tmp, subprojects)
    status, out = run_captured(sg.cmd_push, argparse.Namespace(name=None))
    check("normal push succeeds", status == 0, out)
    mirror = sg.MIRRORS / "libass.git"
    check("mirror created", mirror.is_dir())
    if mirror.is_dir():
        mirror_head = git(target, "--git-dir", str(mirror), "rev-parse", "refs/heads/main")
        check("mirror holds the branch", mirror_head == git(target, "rev-parse", "HEAD"))
    check("origin push URL rewritten to the mirror",
          git(target, "remote", "get-url", "--push", "origin").replace("\\", "/").endswith(".local-forks/libass.git"))


def test_fetch_skips_mirror(tmp):
    subprojects = tmp / "subprojects"
    bare = make_bare(tmp, "up.git")
    target = make_clone(bare, subprojects / "libass")
    # A mirror remote pointing at a path that does not exist: fetching it
    # would fail, so a green result proves it was skipped.
    git(target, "remote", "add", "mirror", str(tmp / "does-not-exist.git"))
    patch_globals(tmp, subprojects)
    status, out = run_captured(sg.cmd_fetch, argparse.Namespace(name=None))
    check("fetch ok with bogus mirror remote", status == 0, out)
    check("mirror not fetched", "fetch mirror" not in out, out)
    check("origin fetched", "fetch origin" in out, out)


def test_status_surfaces_own_fork_other_push_urls(tmp):
    subprojects = tmp / "subprojects"
    bare = make_bare(tmp, "up.git")
    target = make_clone(bare, subprojects / "libplacebo")
    git(target, "remote", "set-url", "--push", "origin", "https://example.invalid/own/libplacebo.git")
    git(target, "remote", "add", "upstream", "https://example.invalid/videolan/libplacebo.git")
    patch_globals(tmp, subprojects)
    status, out = run_captured(sg.cmd_status, argparse.Namespace())
    check("status ok", status == 0, out)
    check("own fork non-origin push URL surfaced with label",
          "[own-fork] upstream=https://example.invalid/videolan/libplacebo.git" in out, out)


def test_status_labels_other_push_urls_by_origin_state(tmp):
    subprojects = tmp / "subprojects"
    bare = make_bare(tmp, "up.git")
    target = make_clone(bare, subprojects / "libass")
    git(target, "remote", "set-url", "--push", "origin", "https://example.invalid/own/libass.git")
    git(target, "remote", "add", "upstream", "https://example.invalid/videolan/libass.git")
    git(target, "remote", "add", "mirror", str(tmp / "mirror.git"))
    patch_globals(tmp, subprojects)
    status, out = run_captured(sg.cmd_status, argparse.Namespace())
    check("status ok before guard", status == 0, out)
    check("origin push URL still shown", "https://example.invalid/own/libass.git" in out, out)
    check("unguarded checkout labeled from actual origin",
          "[unguarded] upstream=https://example.invalid/videolan/libass.git" in out, out)
    check("push-only mirror remote is not listed as an other push URL",
          "mirror=" not in out, out)

    sg.guard(target)
    status, out = run_captured(sg.cmd_status, argparse.Namespace())
    check("status ok after guard", status == 0, out)
    check("guarded checkout labeled from actual origin",
          "[guarded] upstream=https://example.invalid/videolan/libass.git" in out, out)


def test_update_checks_submodule_return_codes(tmp):
    subprojects = tmp / "subprojects"
    bare = make_bare(tmp, "up.git")
    target = make_clone(bare, subprojects / "libjxl-cmake")
    # A superproject: commit a .gitmodules so the update path runs submodules.
    (target / ".gitmodules").write_text("", encoding="utf-8")
    git(target, "add", ".gitmodules")
    git(target, "commit", "-q", "-m", "add gitmodules")
    git(target, "push", "-q", "origin", "main")
    patch_globals(tmp, subprojects)

    # Positive control: real submodule commands on an empty .gitmodules pass.
    status, out = run_captured(sg.cmd_update, argparse.Namespace(name=None))
    check("update with working submodules passes", status == 0, out)

    # Stub: submodule commands fail; everything else runs for real.
    real_run = sg.run

    def failing_submodules(args, cwd, check=False):
        if "submodule" in args:
            return subprocess.CompletedProcess(args, 1, "", "submodule boom")
        return real_run(args, cwd, check)

    sg.run = failing_submodules
    try:
        status, out = run_captured(sg.cmd_update, argparse.Namespace(name=None))
    finally:
        sg.run = real_run
    check("submodule failure fails the update", status == 1, out)
    check("submodule failure reported", "submodule" in out.lower(), out)


def main():
    tests = [
        test_exclude_orphan_refused,
        test_exclude_rewrite_preserves_surroundings,
        test_guard_propagates_refusal,
        test_push_detached_refused_before_guard,
        test_push_refuses_orphan_before_guard,
        test_push_lands_in_mirror,
        test_fetch_skips_mirror,
        test_status_surfaces_own_fork_other_push_urls,
        test_status_labels_other_push_urls_by_origin_state,
        test_update_checks_submodule_return_codes,
    ]
    for test in tests:
        with tempfile.TemporaryDirectory(prefix="subproject-git-test-") as tmp:
            try:
                test(Path(tmp))
            except Exception as exc:  # noqa: BLE001 - report and continue
                check(f"{test.__name__} ran without error", False, repr(exc))
    if FAILURES:
        print(f"{len(FAILURES)} check(s) failed: {', '.join(FAILURES)}")
        return 1
    print(f"all {len(tests)} scratch-repository tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
