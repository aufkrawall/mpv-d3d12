#!/usr/bin/env python3
"""Inspect and maintain the git checkouts under subprojects/.

Every directory under ``subprojects/`` that contains a ``.git`` is an
independent repository: mpv's tree ignores ``/subprojects/*``, so nothing in
them is part of this repository, and each one has its own remotes. That is
convenient for updating a dependency and dangerous for pushing: a stray push
inside ``subprojects/libass`` goes to ``github.com/libass/libass``.

This tool keeps fetch/update working while making a push land in our own copy:

* ``status``   - name, describe, dirty state, ahead/behind and push target
                 (plus the non-origin push URLs guard never rewrites, labeled
                 own-fork/guarded)
* ``fetch``    - ``git fetch --tags --prune`` in every checkout
* ``update``   - fast-forward to the upstream branch (refuses dirty or detached)
* ``guard``    - point each checkout's push URL at ``.local-forks/<name>.git``
                 (a bare repository next to the build, created on first push),
                 so ``git push`` can never reach an upstream project, and set
                 ``pull.rebase=true`` so a sync replays local edits instead of
                 merging them into a merge commit
* ``push``     - push the current branch into that local mirror

``libplacebo`` is different: it is our own fork, so its ``origin`` keeps the
real push URL and ``guard`` leaves it alone. Commit local changes there and push
them normally; CI and the release build consume that branch head.

Usage::

    python TOOLS/subproject-git.py status
    python TOOLS/subproject-git.py fetch
    python TOOLS/subproject-git.py update libass
    python TOOLS/subproject-git.py guard
    python TOOLS/subproject-git.py push libass
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SUBPROJECTS = ROOT / "subprojects"
MIRRORS = SUBPROJECTS / ".local-forks"

# Our own fork: a push here is intentional and goes to GitHub.
OWN_FORKS = {"libplacebo"}

# Files this fork's build writes into a checkout, or that a checkout's own build
# generates in place. They belong to no upstream commit, so they are excluded
# through .git/info/exclude (never through a tracked .gitignore, which would be
# a patch against someone else's repository). Anything not listed here still
# shows up in `git status`, so a real upstream change is never hidden.
SCRATCH = {
    "*": [".meson-subproject-wrap-hash.txt"],
    "aom-cmake": ["av1_rtcd.h"],
    "ff-nvcodec-headers": ["meson.build"],
    "ffmpeg": ["cuda_llvm_test-*.s"],
    "libsixel-cmake": ["FETCH_HEAD", "HEAD", "config", "description", "hooks/"],
    "shaderc_cmake": ["p.diff", "p.diff.applied", "p.diff.failed"],
    "srt-cmake": ["srt/"],
    "subrandr": ["meson.build"],
    "vpl-cmake": ["api/mfx*.h"],
    "x265-cmake": ["CMakeLists.txt"],
}
BLOCK_START = "# >>> subproject-git.py scratch files"
BLOCK_END = "# <<< subproject-git.py scratch files"


def run(args: list[str], cwd: Path, check: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(
        args,
        cwd=cwd,
        check=check,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def checkouts() -> list[Path]:
    if not SUBPROJECTS.is_dir():
        return []
    return [p for p in sorted(SUBPROJECTS.iterdir()) if (p / ".git").exists()]


def git_out(path: Path, *args: str) -> str:
    proc = run(["git", *args], path)
    return proc.stdout.strip() if proc.returncode == 0 else ""


def describe(path: Path) -> str:
    return git_out(path, "describe", "--tags", "--always", "--dirty") or "?"


def branch(path: Path) -> str:
    return git_out(path, "rev-parse", "--abbrev-ref", "HEAD")


def upstream(path: Path) -> str:
    return git_out(path, "rev-parse", "--abbrev-ref", "--symbolic-full-name", "@{u}")


def ahead_behind(path: Path) -> str:
    up = upstream(path)
    if not up:
        return "-"
    counts = git_out(path, "rev-list", "--count", "--left-right", f"{up}...HEAD")
    if not counts:
        return "-"
    behind, ahead = counts.split()
    return f"+{ahead}/-{behind}"


def dirty(path: Path) -> bool:
    return bool(git_out(path, "status", "--porcelain"))


def first_line(proc: subprocess.CompletedProcess, limit: int = 160) -> str:
    text = (proc.stderr or proc.stdout).strip()
    return text.splitlines()[0][:limit] if text else "(no output)"


def push_url(path: Path, remote: str = "origin") -> str:
    return git_out(path, "remote", "get-url", "--push", remote)


def short_push(path: Path) -> str:
    url = push_url(path)
    if not url:
        return "-"
    try:
        return Path(url).relative_to(ROOT).as_posix()
    except ValueError:
        return url


def other_push_urls(path: Path) -> str:
    """Push URLs of remotes other than origin, which `guard` never rewrites.

    Shown for every checkout, labeled by relationship: a stray
    `git push <remote>` reaches these URLs. Own forks keep a real origin on
    purpose, so their non-origin remotes (libplacebo's `upstream` = videolan)
    are the ones to watch. Labels reflect the current origin push URL:
    [own-fork], [guarded] once origin points at the local mirror, or
    [unguarded] before that. Any additional remote still pushes to its real
    URL. The push-only `mirror` remote is skipped - it is the guarded target
    itself and already visible as origin's push URL after guard.
    """
    urls = []
    for remote in git_out(path, "remote").split():
        if remote in ("origin", "mirror"):
            continue
        url = push_url(path, remote)
        if url:
            urls.append(f"{remote}={url}")
    if not urls:
        return "-"
    if path.name in OWN_FORKS:
        label = "own-fork"
    else:
        origin = push_url(path)
        label = ("guarded" if Path(origin).as_posix().endswith(
            f".local-forks/{path.name}.git") else "unguarded")
    return f"[{label}] " + "; ".join(urls)


def exclude_refusal(path: Path) -> str | None:
    """Refusal message when .git/info/exclude carries an unterminated block.

    Read-only: safe to call before any mutation, so cmd_guard/cmd_push can
    refuse without touching remotes, config or mirrors.
    """
    git_dir = git_out(path, "rev-parse", "--absolute-git-dir")
    if not git_dir:
        return None
    target = Path(git_dir) / "info" / "exclude"
    if not target.is_file():
        return None
    _, sep, tail = target.read_text(encoding="utf-8").partition(BLOCK_START)
    if sep and BLOCK_END not in tail:
        return f"refused: unterminated scratch block in {target}; repair .git/info/exclude by hand"
    return None


def exclude_scratch(path: Path) -> str:
    """Keep this fork's build artifacts out of `git status` for one checkout."""
    refusal = exclude_refusal(path)
    if refusal:
        return refusal
    git_dir = git_out(path, "rev-parse", "--absolute-git-dir")
    if not git_dir:
        return "no git dir"
    target = Path(git_dir) / "info" / "exclude"
    target.parent.mkdir(parents=True, exist_ok=True)
    text = target.read_text(encoding="utf-8") if target.is_file() else ""
    head, _, tail = text.partition(BLOCK_START)
    tail = tail.partition(BLOCK_END)[2] if BLOCK_END in tail else ""
    patterns = SCRATCH["*"] + SCRATCH.get(path.name, [])
    block = "\n".join([BLOCK_START, *patterns, BLOCK_END])
    updated = f"{head.rstrip()}\n{block}\n{tail.lstrip()}"
    if updated != text:
        # Atomic replace via a temporary sibling: a crash mid-write must not
        # leave the half-written block that exclude_refusal later refuses.
        fd, tmp_name = tempfile.mkstemp(
            dir=str(target.parent), prefix=target.name + ".", suffix=".tmp"
        )
        try:
            with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as handle:
                handle.write(updated)
            os.replace(tmp_name, target)
        except BaseException:
            try:
                os.unlink(tmp_name)
            except OSError:
                pass
            raise
        return f"excluded {len(patterns)} artifact pattern(s)"
    return "artifacts already excluded"


def mirror_path(name: str) -> Path:
    return MIRRORS / f"{name}.git"


def guard(path: Path) -> str:
    name = path.name
    if name in OWN_FORKS:
        return "kept (own fork)"
    remote = "origin"
    if not push_url(path, remote):
        return "no origin"
    target = mirror_path(name)
    if not target.is_dir():
        target.parent.mkdir(parents=True, exist_ok=True)
        run(["git", "init", "--bare", "--quiet", str(target)], ROOT, check=True)
    # The wrap checkouts are shallow (depth = 1, see the generated wraps), and a
    # shallow push is only accepted by a receiver configured for it.
    run(["git", "-C", str(target), "config", "receive.shallowUpdate", "true"], ROOT, check=False)
    # The Windows system gitconfig sets pull.rebase=false, so a VS Code "Sync"
    # would merge upstream into a local commit instead of replaying it on top.
    # Rebasing keeps the local edit a single clean commit above upstream.
    run(["git", "config", "pull.rebase", "true"], path, check=False)
    # A dedicated remote for the mirror: origin's tracking ref follows the
    # upstream project, so --force-with-lease against origin would compare
    # against the wrong side and reject a legitimate rewrite.
    if "mirror" in git_out(path, "remote").split():
        run(["git", "remote", "set-url", "mirror", str(target)], path, check=False)
    else:
        run(["git", "remote", "add", "mirror", str(target)], path, check=False)
    run(["git", "fetch", "--quiet", "mirror"], path, check=False)
    current = push_url(path, remote)
    if Path(current).as_posix().endswith(f".local-forks/{name}.git"):
        return f"guarded -> {target.relative_to(ROOT).as_posix()}"
    run(["git", "remote", "set-url", "--push", remote, str(target)], path, check=True)
    return f"guarded -> {target.relative_to(ROOT).as_posix()}"


def cmd_status(_: argparse.Namespace) -> int:
    rows = []
    for path in checkouts():
        rows.append(
            (
                path.name,
                describe(path),
                "dirty" if dirty(path) else "clean",
                ahead_behind(path),
                short_push(path),
                other_push_urls(path),
            )
        )
    if not rows:
        print("no subproject checkouts")
        return 0
    header = ("name", "describe", "state", "ahead", "push", "other-push")
    widths = [max(len(str(row[i])) for row in rows + [header]) for i in range(len(header))]
    print("  ".join(h.ljust(w) for h, w in zip(header, widths)))
    for row in rows:
        print("  ".join(str(v).ljust(w) for v, w in zip(row, widths)))
    return 0


def cmd_fetch(args: argparse.Namespace) -> int:
    failed = 0
    for path in [p for p in checkouts() if not args.name or p.name == args.name]:
        remotes = git_out(path, "remote").split()
        # The mirror remote is push-only (a local bare repository that exists
        # to receive pushes); fetching from it is pointless and fails while it
        # does not exist yet.
        fetch_remotes = [r for r in remotes if r != "mirror"]
        if remotes and not fetch_remotes:
            print(f"{path.name:<20} fetch skipped: only the push-only mirror remote")
            continue
        for remote in fetch_remotes or ["origin"]:
            proc = run(["git", "fetch", "--tags", "--prune", remote], path)
            state = "ok" if proc.returncode == 0 else "FAILED"
            print(f"{path.name:<20} fetch {remote:<8} {state}")
            if proc.returncode != 0:
                failed += 1
                print((proc.stderr or proc.stdout).strip()[:400])
    return 1 if failed else 0


def cmd_update(args: argparse.Namespace) -> int:
    targets = [p for p in checkouts() if not args.name or p.name == args.name]
    if not targets:
        print(f"no checkout named {args.name}")
        return 1
    status = 0
    for path in targets:
        current = branch(path)
        if dirty(path):
            print(f"{path.name:<20} skipped: work tree is dirty")
            status = 1
            continue
        if current in ("HEAD", ""):
            print(f"{path.name:<20} skipped: detached HEAD (check out a branch first)")
            status = 1
            continue
        proc = run(["git", "pull", "--ff-only", "--tags"], path)
        if proc.returncode == 0 and (path / ".gitmodules").is_file():
            # A superproject update does not move submodules (libjxl's brotli
            # and sjpeg stay on the previous commits and show as modified).
            sync = run(["git", "submodule", "sync", "--recursive"], path)
            update = run(["git", "submodule", "update", "--init", "--recursive"], path)
            if sync.returncode != 0 or update.returncode != 0:
                failed = update if update.returncode != 0 else sync
                print(f"{path.name:<20} FAILED: submodule sync/update: {first_line(failed)}")
                status = 1
                continue
        if proc.returncode == 0:
            print(f"{path.name:<20} {current} -> {describe(path)}")
        else:
            print(f"{path.name:<20} FAILED: {first_line(proc)}")
            status = 1
    return status


def cmd_guard(_: argparse.Namespace) -> int:
    status = 0
    for path in checkouts():
        refusal = exclude_refusal(path)
        if refusal:
            # Refuse before guard() touches remotes, config or mirrors.
            print(f"{path.name:<20} {refusal}")
            status = 1
            continue
        print(f"{path.name:<20} {guard(path)}; {exclude_scratch(path)}")
    return status


def cmd_push(args: argparse.Namespace) -> int:
    targets = [p for p in checkouts() if not args.name or p.name == args.name]
    if not targets:
        print(f"no checkout named {args.name}")
        return 1
    status = 0
    for path in targets:
        if path.name in OWN_FORKS:
            print(f"{path.name:<20} refused: own fork, push it directly")
            status = 1
            continue
        current = branch(path)
        if current in ("HEAD", ""):
            # Refuse before guard() runs: guard mutates remotes and config and
            # creates the mirror, and a detached HEAD must not leave any of
            # that behind for a push that is refused anyway.
            print(f"{path.name:<20} refused: detached HEAD")
            status = 1
            continue
        refusal = exclude_refusal(path)
        if refusal:
            # Same preflight as cmd_guard: no mutation on refusal.
            print(f"{path.name:<20} {refusal}")
            status = 1
            continue
        guard(path)
        run(["git", "fetch", "--quiet", "mirror"], path, check=False)
        # A rebase rewrites the branch, so the mirror's copy is not an ancestor
        # any more; the lease makes that rewrite explicit and bounded.
        proc = run(
            ["git", "push", "--quiet", "--force-with-lease", "mirror", f"{current}:refs/heads/{current}"],
            path,
        )
        if proc.returncode == 0:
            print(f"{path.name:<20} {current} -> {mirror_path(path.name).relative_to(ROOT).as_posix()}")
        else:
            print(f"{path.name:<20} FAILED: {(proc.stderr or proc.stdout).strip()[:300]}")
            status = 1
    return status


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Inspect, fetch, update and safely push the subproject checkouts.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__.split("Usage::")[1] if "Usage::" in __doc__ else None,
    )
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("status", help="show state and push target of every checkout").set_defaults(func=cmd_status)
    fetch = sub.add_parser("fetch", help="git fetch --tags --prune in every checkout")
    fetch.add_argument("name", nargs="?", help="checkout name (default: all)")
    fetch.set_defaults(func=cmd_fetch)
    update = sub.add_parser("update", help="fast-forward a clean checkout to its upstream branch")
    update.add_argument("name", nargs="?", help="checkout name (default: all)")
    update.set_defaults(func=cmd_update)
    sub.add_parser("guard", help="point push URLs at local mirrors instead of upstream").set_defaults(func=cmd_guard)
    push = sub.add_parser("push", help="push the current branch into its local mirror")
    push.add_argument("name", nargs="?", help="checkout name (default: all)")
    push.set_defaults(func=cmd_push)
    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
