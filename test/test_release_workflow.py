#!/usr/bin/env python3
"""Static regression tests for the release workflow and its tooling.

Guards the shapes that caused real release failures or silent drift, without
needing a CI run:

  * trigger: manual dispatch only. The workflow must not run on a tag push
    (a Windows release job bills roughly two hours of Actions minutes), so it
    takes the tag as a ``workflow_dispatch`` input, every job checks out that
    input, and ``publish`` resolves the tag commit instead of using
    ``github.sha``, which on a dispatched run is the branch tip,
  * publish job step order (checkout before download-artifact, because
    actions/checkout removes an existing workspace's contents when .git is
    absent and would delete the downloaded dist/ assets) and the asset
    layout (release-assets artifact <-> dist <-> publish-release.sh),
  * job-scoped permissions (deny-all top level, contents:read for
    preflight/windows, contents:write only for publish) and
    persist-credentials: false on every checkout,
  * every third-party action pinned to a full commit SHA with its version
    comment, plus dependabot watching github-actions,
  * ccache: content/toolchain key with a restore prefix, save only on success,
    no pre-created CCACHE_DIR, and a stats gate that fails the job on zero
    cacheable calls or a missing ccache,
  * one tightened tag regex everywhere (stable and -merge. tags accepted, junk
    rejected) with the tag passed through env, never source interpolation,
  * packaging parity between the workflow, TOOLS/simulate-ci.ps1 and the real
    packager in build-release.py (same file set, no Vulkan DLL - the loader is
    linked statically),
  * publish-release.sh: mktemp notes with trap cleanup, conditional acceptance
    paragraph, existing-release edit before the clobber upload, and notes that
    state the actual maintenance policy.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORKFLOW = ROOT / ".github" / "workflows" / "release-on-merge.yml"
SIM = ROOT / "TOOLS" / "simulate-ci.ps1"
PUBLISH = ROOT / "TOOLS" / "publish-release.sh"
DEPENDABOT = ROOT / ".github" / "dependabot.yml"
BUILD_RELEASE = ROOT / "build-release.py"

FAILURES = []


def check(name, condition, detail=""):
    if condition:
        print(f"ok: {name}")
    else:
        print(f"FAIL: {name} {detail}")
        FAILURES.append(name)


def job_block(text, name):
    """Text of one job, from '  <name>:' to the next job definition or EOF."""
    lines = text.splitlines()
    start = next((i for i, line in enumerate(lines) if line == f"  {name}:"), None)
    if start is None:
        raise AssertionError(f"job {name} not found")
    end = len(lines)
    for j in range(start + 1, len(lines)):
        if re.match(r"^  \S.*:\s*$", lines[j]):
            end = j
            break
    return "\n".join(lines[start:end])


def step_block(job_text, name):
    """Text of one step ('- name: <name>') within a job block."""
    lines = job_text.splitlines()
    start = next((i for i, line in enumerate(lines) if line.strip() == f"- name: {name}"), None)
    if start is None:
        raise AssertionError(f"step {name} not found")
    end = len(lines)
    for j in range(start + 1, len(lines)):
        if re.match(r"^\s*- (name|uses):", lines[j]):
            end = j
            break
    return "\n".join(lines[start:end])


def main():
    text = WORKFLOW.read_text(encoding="utf-8")
    sim = SIM.read_text(encoding="utf-8")
    pubsh = PUBLISH.read_text(encoding="utf-8")
    pre = job_block(text, "preflight")
    win = job_block(text, "windows")
    pub = job_block(text, "publish")

    # --- publish step order and asset layout -------------------------------
    checkout_at = pub.find("actions/checkout@")
    download_at = pub.find("actions/download-artifact@")
    check("publish job has checkout and download-artifact", checkout_at >= 0 and download_at >= 0)
    check("publish checkout runs before download-artifact", 0 <= checkout_at < download_at,
          f"checkout@{checkout_at} download@{download_at}")
    check("checkout comment states the confirmed mechanism, not git clean",
          "git clean" not in text)
    check("publish downloads the release-assets artifact", re.search(r"name:\s*release-assets", pub))
    check("publish downloads into dist", re.search(r"(?m)^\s*path:\s*dist\s*$", pub))
    check("windows uploads the release-assets artifact",
          re.search(r"name:\s*release-assets", win) and re.search(r"(?m)^\s*path:\s*release-assets\s*$", win))
    check("publish-release.sh defaults ASSETS_DIR to dist", 'ASSETS_DIR="${ASSETS_DIR:-dist}"' in pubsh)

    # --- permissions and credential persistence ----------------------------
    check("top-level permissions deny everything", re.search(r"(?m)^permissions:\s*\{\}\s*$", text))
    check("preflight is contents:read only",
          "contents: read" in pre and "contents: write" not in pre)
    check("windows is contents:read only",
          "contents: read" in win and "contents: write" not in win)
    check("publish is contents:write", "contents: write" in pub)
    checkouts = len(re.findall(r"uses:\s*actions/checkout@", text))
    dropped = len(re.findall(r"persist-credentials:\s*false", text))
    check("every checkout drops persisted credentials",
          checkouts >= 4 and checkouts == dropped, f"{checkouts} checkouts vs {dropped} persist-credentials:false")

    # --- pinned actions and dependabot --------------------------------------
    uses = list(re.finditer(r"uses:\s*(\S+)@(\S+?)(?:\s*#\s*(\S+))?\s*$", text, re.M))
    check("workflow uses third-party actions", len(uses) >= 5, str(len(uses)))
    for m in uses:
        action, ref, comment = m.groups()
        check(f"{action} pinned to a full commit SHA", bool(re.fullmatch(r"[0-9a-f]{40}", ref)), ref)
        check(f"{action} keeps its version comment", bool(re.fullmatch(r"v\d+", comment or "")), comment)
    check("dependabot.yml exists", DEPENDABOT.is_file())
    if DEPENDABOT.is_file():
        check("dependabot watches github-actions",
              "package-ecosystem: github-actions" in DEPENDABOT.read_text(encoding="utf-8"))

    # --- ccache workflow shape ----------------------------------------------
    check("no per-run timestamp cache key", "cache-key" not in text and "Get-Date" not in text)
    check("content/toolchain cache key", "hashFiles(" in text)
    check("restore prefix present",
          "restore-keys" in win and "windows-x64-clangcl-sdk26100-" in win)
    save_step = step_block(win, "Save compiler cache")
    check("cache save is not unconditional", "if: always()" not in save_step)
    check("restore and save share the key expression",
          save_step.count("hashFiles(") == 1 and step_block(win, "Restore compiler cache").count("hashFiles(") == 1)
    key_args = re.findall(r"key:\s*windows-x64-clangcl-sdk26100-\$\{\{\s*hashFiles\(([^)]*)\)", text)
    check("both cache steps hash files", len(key_args) == 2, str(key_args))
    for args in key_args:
        check("cache key includes the workflow toolchain pins",
              ".github/workflows/release-on-merge.yml" in args, args)
        check("cache key includes build-release.py", "build-release.py" in args, args)
        check("cache key includes rust-toolchain.toml", "rust-toolchain.toml" in args, args)
        check("cache key excludes MPV_VERSION (version bumps must not force a cold cache)",
              "MPV_VERSION" not in args, args)
    check("no pre-created CCACHE_DIR",
          "Prepare compiler cache directory" not in text
          and "New-Item -ItemType Directory -Force -Path $env:CCACHE_DIR" not in text)
    stats_step = step_block(win, "Verify compiler cache statistics")
    check("stats gate parses cacheable calls", "Cacheable calls" in stats_step)
    check("stats gate fails the job", "throw" in stats_step)
    check("stats gate runs after a successful build", "steps.build.outcome == 'success'" in stats_step)
    check("job env CC/CXX are plain clang-cl",
          re.search(r"(?m)^      CC: clang-cl\s*$", text) and re.search(r"(?m)^      CXX: clang-cl\s*$", text))
    check("no broken bare ccache prefix in job env",
          not re.search(r"(?m)^\s+CC:\s*ccache", text) and not re.search(r"(?m)^\s+CXX:\s*ccache", text))

    # --- tag validation: one regex, env passthrough --------------------------
    bash_match = re.search(r"=~ (\^v\S+)\s*\]\]", pre)
    check("preflight tag regex found", bash_match is not None)
    pattern = bash_match.group(1) if bash_match else ""
    pwsh_patterns = re.findall(r"-notmatch '(\^v[^']+)'", text + "\n" + sim)
    check("pwsh tag regexes found", len(pwsh_patterns) >= 2, str(pwsh_patterns))
    check("one tag regex everywhere", len({pattern, *pwsh_patterns}) == 1,
          f"bash={pattern} pwsh={pwsh_patterns}")
    good_tags = ["v0.42.0-d3d12-0.2", "v0.42.0-d3d12-0.1-merge.20261219.a2b1efb9fdf1", "v1.0.0"]
    bad_tags = ["v", "v/foo", "v foo", "v';x", "v-merge", "1.2.3", "v0.42.0 d3d12", "v.", "v_"]
    for tag in good_tags:
        check(f"tag accepted: {tag}", bool(re.fullmatch(pattern, tag)))
    for tag in bad_tags:
        check(f"tag rejected: {tag}", not re.fullmatch(pattern, tag))
    check("no ref_name/sha interpolation into script source",
          "'${{ github.ref_name }}'" not in text and '"${{ github.sha }}"' not in text)
    check("preflight passes the tag through env",
          "RELEASE_TAG: ${{ inputs.tag }}" in pre and 'tag="$RELEASE_TAG"' in pre)
    check("packaging passes the tag through env",
          "RELEASE_TAG: ${{ inputs.tag }}" in win and "$env:RELEASE_TAG" in win)

    # --- trigger: manual dispatch only, a tag push must not spend minutes ---
    # Local builds are the default release producer (build-release.py
    # --release); this workflow is the fallback and may only start on request.
    check("workflow has no push trigger", re.search(r"(?m)^  push:\s*$", text) is None)
    check("workflow is dispatched by hand",
          re.search(r"(?m)^  workflow_dispatch:\s*$", text) is not None)
    dispatch = text.split("  workflow_dispatch:", 1)[-1].split("\nconcurrency:", 1)[0]
    check("dispatch takes the release tag as an input",
          re.search(r"(?m)^      tag:\s*$", dispatch) is not None
          and "required: true" in dispatch)
    for name, block in (("preflight", pre), ("windows", win), ("publish", pub)):
        check(f"{name} checks out the dispatched tag", "ref: ${{ inputs.tag }}" in block)
    check("no job still depends on the pushed ref",
          "github.ref_name" not in text and "github.ref }}" not in text)
    check("publish targets the tag commit, not the dispatch branch",
          'GITHUB_SHA="$(git rev-parse HEAD)"' in pub
          and "bash TOOLS/publish-release.sh" in pub)
    check("publish states CI provenance for the notes",
          "BUILD_HOST: GitHub-hosted Windows runner images" in pub)

    # --- packaging parity ----------------------------------------------------
    pkg_step = step_block(win, "Package Windows release")
    anchor = 'Write-Step "Package Windows release (workflow file set)"'
    sim_pkg = sim.split(anchor, 1)[-1].split("# ------", 1)[0] if anchor in sim else ""
    markers = [
        "Copy-Item build/mpv.exe, build/mpv.com",
        "mpv-*.bat",
        "Copy-Item etc/mpv-d3d12.conf",
        "Copy-Item etc/input-d3d12.conf",
        "mpv\\mpv.conf",
        "mpv\\input.conf",
        "LICENSE.GPL",
        "LICENSE.GPL3",
        "LICENSE.LGPL",
        "THIRD-PARTY-NOTICES.md",
        "build-inputs.txt",
    ]
    for marker in markers:
        check(f"workflow packaging references {marker}", marker in pkg_step)
        check(f"simulator packaging references {marker}", marker in sim_pkg)
    vulkan_needle = "vulkan-" + "*.dll"
    check("workflow copies no Vulkan DLL", vulkan_needle not in text)
    check("simulator copies no Vulkan DLL", vulkan_needle not in sim)
    br = BUILD_RELEASE.read_text(encoding="utf-8")
    check("real packager copies no Vulkan DLL glob", vulkan_needle not in br)
    check("real packager ships mpv.conf", '"mpv-d3d12.conf"' in br and '"mpv/mpv.conf"' in br)
    check("real packager ships input.conf", '"input-d3d12.conf"' in br and '"mpv/input.conf"' in br)
    check("real packager ships build-inputs.txt", "build-inputs.txt" in br)

    # --- simulator fidelity ---------------------------------------------------
    check("simulator simulates the preflight tag check",
          "MPV_VERSION" in sim and "-merge\\." in sim)
    check("simulator lints the workflow",
          "Assert-WorkflowLint" in sim and "actions/download-artifact@" in sim)

    check("simulator creates the tool folders before copying into them",
          0 <= sim.find("New-Item -ItemType Directory -Force -Path $nasmDir")
          < sim.find("'nasm') + '\\*') $nasmDir")
          and 0 <= sim.find("New-Item -ItemType Directory -Force -Path $ccacheDir")
          < sim.find("($ccacheParent + '\\*') $ccacheDir"))

    # --- dev-shell.ps1 --------------------------------------------------------
    # $args[1..($args.Count - 1)] counts down for a single argument, and reads
    # past the end of the array.
    dev_shell = "\n".join(
        line for line in (ROOT / "TOOLS" / "dev-shell.ps1")
        .read_text(encoding="utf-8").splitlines()
        if not line.lstrip().startswith("#"))
    check("dev-shell handles commands without arguments",
          "$args[1.." not in dev_shell and "Select-Object -Skip 1" in dev_shell)
    check("dev-shell passes on the exit code of the command",
          dev_shell.rstrip().endswith("{ exit $LASTEXITCODE }"))

    # --- publish-release.sh shape ---------------------------------------------
    check("publish script writes notes via mktemp with trap cleanup",
          "mktemp" in pubsh and "trap" in pubsh and "cat > release-notes.md" not in pubsh)
    check("publish script inspects isDraft and distinguishes view failures",
          "--json isDraft" in pubsh and "release not found" in pubsh and "cannot inspect" in pubsh)
    exists_branch = pubsh.split('if [[ "$exists" == 1 ]]; then', 1)[-1].split("\nelse\n", 1)[0]
    check("publish script uploads assets before editing title/notes",
          0 <= exists_branch.find("gh release upload") < exists_branch.find('gh "${edit_args[@]}"'),
          exists_branch[:400])
    check("publish script edits existing releases and publishes drafts",
          "release edit" in pubsh and "--draft=false" in pubsh)
    check("acceptance claim is gated on the report's pass flag",
          "report_passed" in pubsh
          and 'report.get("passed") is True' in pubsh
          and '"$report_passed" == true' in pubsh)
    check("a failed report needs the explicit override",
          "ALLOW_FAILED_ACCEPTANCE" in pubsh)
    check("notes state the actual maintenance policy",
          "Pull requests are the supported way" in pubsh)
    check("notes no longer claim a staffed issue tracker", "issue tracker" not in pubsh)

    if FAILURES:
        print(f"{len(FAILURES)} check(s) failed: {', '.join(FAILURES)}")
        return 1
    print("all release-workflow checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
