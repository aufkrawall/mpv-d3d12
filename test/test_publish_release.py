#!/usr/bin/env python3
"""Behavioral tests for TOOLS/publish-release.sh with a mocked `gh`.

Runs the real script under bash with a fake `gh` on PATH that logs every call
and fails on demand, proving the ordering and error-handling guarantees:

  * assets upload BEFORE the title/notes edit, so an upload failure leaves a
    draft unpublished and never moves Latest (the edit with --draft=false /
    --latest never runs),
  * a `gh release view` failure that is not "release not found" (auth /
    network) aborts instead of being treated as absence, which could create a
    duplicate release; only a genuine not-found takes the create path,
  * the stable vs -merge. prerelease/latest distinction holds on both create
    and edit,
  * notes go to a mktemp file cleaned up by the trap, and the acceptance
    paragraph is conditional on the report being attached.

Skips cleanly (exit 0) when no bash is available.
"""

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "TOOLS" / "publish-release.sh"

FAILURES = []


def check(name, condition, detail=""):
    if condition:
        print(f"ok: {name}")
    else:
        print(f"FAIL: {name} {detail}")
        FAILURES.append(name)


def find_bash():
    # Git for Windows first: depending on the order of PATH, a plain "bash" is
    # the WSL launcher in WindowsApps or System32, which starts a Linux system
    # (if there is any) that knows neither these paths nor the mocked gh.
    candidates = [
        r"C:\Program Files\Git\bin\bash.exe",
        r"C:\Program Files\Git\usr\bin\bash.exe",
        r"C:\Program Files (x86)\Git\bin\bash.exe",
        shutil.which("bash"),
    ]
    for candidate in candidates:
        if not candidate or not Path(candidate).is_file():
            continue
        if Path(candidate).parent.name.lower() in ("windowsapps", "system32"):
            continue
        return candidate
    return None


def posix_path(path):
    """Convert a Windows path to the POSIX form MSYS bash expects."""
    path = path.replace("\\", "/")
    if len(path) >= 3 and path[1] == ":":
        path = "/" + path[0].lower() + path[2:]
    return path


MOCK_GH = """#!/usr/bin/env bash
echo "GH-CALLED: $*" >> "$MOCK_LOG"
if [[ "$1" == "release" && "$2" == "view" ]]; then
  case "${MOCK_VIEW_MODE:-ok}" in
    not-found) echo "release not found" >&2; exit 1 ;;
    auth-fail) echo "HTTP 401: Bad credentials" >&2; exit 1 ;;
  esac
  echo "${MOCK_IS_DRAFT:-false}"
  exit 0
fi
if [[ "$1" == "release" && "$2" == "upload" && "${MOCK_UPLOAD_FAIL:-0}" == "1" ]]; then
  echo "upload failed" >&2; exit 1
fi
if [[ "$1" == "release" && "$2" == "edit" && "${MOCK_EDIT_FAIL:-0}" == "1" ]]; then
  echo "edit failed" >&2; exit 1
fi
for ((i=1; i<=$#; i++)); do
  if [[ "${!i}" == "--notes-file" ]]; then
    j=$((i+1)); cp "${!j}" "$MOCK_NOTES_CAPTURE" 2>/dev/null || true
  fi
done
exit 0
"""


class Workspace:
    """One temp dir with mock bin, dist assets and a run dir."""

    def __init__(self, bash, root):
        self.bash = bash
        self.root = root
        self.bin = root / "bin"
        self.dist = root / "dist"
        self.run = root / "run"
        for d in (self.bin, self.dist, self.run):
            d.mkdir(parents=True, exist_ok=True)
        self.mock = self.bin / "gh"
        self.mock.write_text(MOCK_GH, encoding="utf-8", newline="\n")
        # MSYS bash needs the exec bit; chmod through the same bash.
        subprocess.run([bash, "-c", 'chmod +x "$1"', "_", str(self.mock)], check=True)
        self.log = root / "gh.log"
        self.notes_capture = root / "notes-captured.md"

    def run_publish(self, *, tag, version, view_mode="ok", is_draft="false",
                    upload_fail=False, edit_fail=False, with_report=True,
                    build_host=None, report_body='{"passed": true}',
                    extra_env=None):
        (self.dist / "mpv-windows-x86_64.zip").write_text("zip", encoding="utf-8")
        report = self.dist / "d3d12-acceptance.json"
        if with_report:
            report.write_text(report_body, encoding="utf-8")
        elif report.exists():
            report.unlink()
        self.log.write_text("", encoding="utf-8")
        if self.notes_capture.exists():
            self.notes_capture.unlink()
        env = os.environ.copy()
        path_entries = [posix_path(str(self.bin))]
        path_entries += [posix_path(p) for p in env.get("PATH", "").split(os.pathsep) if p]
        env.update({
            "PATH": ":".join(path_entries),
            "MOCK_LOG": posix_path(str(self.log)),
            "MOCK_VIEW_MODE": view_mode,
            "MOCK_IS_DRAFT": is_draft,
            "MOCK_UPLOAD_FAIL": "1" if upload_fail else "0",
            "MOCK_EDIT_FAIL": "1" if edit_fail else "0",
            "MOCK_NOTES_CAPTURE": posix_path(str(self.notes_capture)),
            "GH_REPO": "example/example",
            "TAG": tag,
            "VERSION": version,
            "GITHUB_SHA": "abc123def456",
            "ASSETS_DIR": posix_path(str(self.dist)),
        })
        # The local release path passes BUILD_HOST; the workflow passes its
        # runner image. Neither may leak in from the developer's environment.
        if build_host is None:
            env.pop("BUILD_HOST", None)
        else:
            env["BUILD_HOST"] = build_host
        # Same for the deliberate override that lets a red report through.
        env.pop("ALLOW_FAILED_ACCEPTANCE", None)
        env.update(extra_env or {})
        proc = subprocess.run([self.bash, str(SCRIPT)], cwd=self.run, env=env,
                              capture_output=True, text=True)
        log = self.log.read_text(encoding="utf-8")
        notes = self.notes_capture.read_text(encoding="utf-8") if self.notes_capture.exists() else ""
        return proc, log, notes


def line_no(log, needle):
    for i, line in enumerate(log.splitlines()):
        if needle in line:
            return i
    return -1


def main():
    bash = find_bash()
    if not bash:
        print("SKIP: no bash found; publish-release.sh behavioral tests not run")
        return 0

    with tempfile.TemporaryDirectory(prefix="publish-release-test-") as tmp:
        ws = Workspace(bash, Path(tmp))

        # 1. The view inspects isDraft and distinguishes failure modes.
        proc, log, _ = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2",
                                      view_mode="not-found")
        check("view uses --json isDraft", "--json isDraft" in log, log)
        check("not-found takes the create path", "GH-CALLED: release create" in log, log)
        check("create passes --target", "--target abc123def456" in log, log)

        # 2. Auth/network view failure aborts instead of creating a duplicate.
        proc, log, _ = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2",
                                      view_mode="auth-fail")
        check("auth-fail view aborts", proc.returncode != 0, str(proc.returncode))
        check("auth-fail runs no create", "release create" not in log, log)
        check("auth-fail runs no upload", "release upload" not in log, log)
        check("auth-fail reports the inspection error",
              "cannot inspect" in (proc.stdout + proc.stderr), proc.stdout + proc.stderr)

        # 3. FAILURE ORDER: existing draft + upload failure leaves the draft
        #    unpublished (the edit with --draft=false never runs).
        proc, log, _ = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2",
                                      is_draft="true", upload_fail=True)
        check("upload failure fails the run", proc.returncode != 0, str(proc.returncode))
        check("upload was attempted", "GH-CALLED: release upload" in log, log)
        check("upload failure leaves draft unpublished (no edit)",
              "GH-CALLED: release edit" not in log, log)

        # 4. Existing published release + upload failure: Latest is not moved.
        proc, log, _ = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2",
                                      is_draft="false", upload_fail=True)
        check("published + upload failure runs no edit (Latest unmoved)",
              proc.returncode != 0 and "GH-CALLED: release edit" not in log, log)

        # 5. Success order: upload strictly before edit; draft published last.
        proc, log, _ = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2",
                                      is_draft="true")
        check("successful existing-release run", proc.returncode == 0, proc.stderr)
        up, ed = line_no(log, "GH-CALLED: release upload"), line_no(log, "GH-CALLED: release edit")
        check("upload runs before edit", 0 <= up < ed, f"upload@{up} edit@{ed}")
        check("edit publishes the draft", "--draft=false" in log, log)

        # 6. Stable vs -merge. flags on edit.
        proc, log, _ = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2")
        check("stable edit marks latest", "--latest" in log and "--latest=false" not in log, log)
        proc, log, _ = ws.run_publish(tag="v0.42.0-d3d12-0.1-merge.20261219.a2b1efb9fdf1",
                                     version="0.42.0-d3d12-0.1")
        check("merge edit stays prerelease, not latest",
              "--prerelease" in log and "--latest=false" in log, log)

        # 7. Merge tag on create keeps the prerelease flags.
        proc, log, _ = ws.run_publish(tag="v0.42.0-d3d12-0.1-merge.20261219.a2b1efb9fdf1",
                                     version="0.42.0-d3d12-0.1", view_mode="not-found")
        check("merge create is prerelease, not latest",
              "--prerelease" in log and "--latest=false" in log, log)

        # 8. Edit failure after a successful upload still leaves assets in place.
        proc, log, _ = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2",
                                      edit_fail=True)
        check("edit failure fails the run", proc.returncode != 0, str(proc.returncode))
        check("assets were uploaded before the failed edit",
              "GH-CALLED: release upload" in log, log)

        # 9. Notes hygiene: mktemp file cleaned by the trap, no stray file.
        proc, log, notes = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2")
        notes_path = ""
        for line in log.splitlines():
            if "--notes-file" in line:
                notes_path = line.split("--notes-file", 1)[1].strip().split()[0]
        check("notes file was a temp path", bool(notes_path) and "release-notes.md" not in notes_path,
              notes_path)
        check("notes temp file cleaned by trap",
              bool(notes_path) and not Path(notes_path).exists(), notes_path)
        check("no stray release-notes.md in cwd",
              not (ws.run / "release-notes.md").exists())
        check("notes claim acceptance when report present",
              "WARP acceptance matrix passed" in notes, notes[:200])

        # 10. Missing report: warning, no report asset, conditional paragraph.
        proc, log, notes = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2",
                                          view_mode="not-found", with_report=False)
        check("missing report warns", "warning" in (proc.stdout + proc.stderr).lower(),
              proc.stdout + proc.stderr)
        check("missing report not uploaded", "d3d12-acceptance.json" not in log, log)
        check("notes disclaim acceptance without report",
              "No acceptance report was attached" in notes, notes[:200])
        check("notes do not claim passed tests without report",
              "acceptance matrix passed" not in notes, notes[:200])

        # 11. Provenance: the notes name the actual build host.
        proc, log, notes = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2")
        check("default provenance is the CI runner image",
              "Built on GitHub-hosted Windows runner images." in notes, notes[:400])
        proc, log, notes = ws.run_publish(tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2",
                                          build_host="a local Windows x64 machine")
        check("BUILD_HOST overrides the provenance line",
              "Built on a local Windows x64 machine." in notes, notes[:400])
        check("local provenance does not claim a CI runner",
              "GitHub-hosted" not in notes, notes[:400])

        # 12. A report that exists but failed must not become a pass claim.
        proc, log, notes = ws.run_publish(tag="v0.42.0-d3d12-0.2",
                                          version="0.42.0-d3d12-0.2",
                                          report_body='{"passed": false}')
        check("red report is refused", proc.returncode != 0, str(proc.returncode))
        check("refusal names the override",
              "ALLOW_FAILED_ACCEPTANCE=1" in (proc.stdout + proc.stderr),
              proc.stdout + proc.stderr)
        check("refused run published nothing", "GH-CALLED: release" not in log, log)

        # 13. The deliberate override publishes with honest notes.
        proc, log, notes = ws.run_publish(tag="v0.42.0-d3d12-0.2",
                                          version="0.42.0-d3d12-0.2",
                                          report_body='{"passed": false}',
                                          extra_env={"ALLOW_FAILED_ACCEPTANCE": "1"})
        check("override publishes", "GH-CALLED: release" in log, log)
        check("override notes do not claim a pass",
              "acceptance matrix passed" not in notes, notes[:400])
        check("override notes point at the attached report",
              "does NOT record a passing matrix" in notes, notes[:400])

        # 14. A report without the flag (older schema) is not a pass either.
        proc, log, notes = ws.run_publish(tag="v0.42.0-d3d12-0.2",
                                          version="0.42.0-d3d12-0.2",
                                          report_body='{}')
        check("report without a pass flag is refused", proc.returncode != 0,
              str(proc.returncode))

        # 15. Every case has a "passed" key of its own. Only the top-level one
        #     is the verdict, regardless of order and formatting.
        cases = '"cases": [{"name": "a", "passed": true}, {"name": "b", "passed": %s}]'
        for name, body in (
            ("compact", '{"passed": false, ' + cases % "false" + "}"),
            ("cases first", "{" + cases % "false" + ', "passed": false}'),
            ("indented", '{\n  "passed": false,\n  ' + cases % "false" + "\n}\n"),
            ("no verdict", "{" + cases % "true" + "}"),
            ("wrong type", '{"passed": "true", ' + cases % "true" + "}"),
            ("not json", '"passed": true'),
        ):
            proc, log, notes = ws.run_publish(tag="v0.42.0-d3d12-0.2",
                                              version="0.42.0-d3d12-0.2",
                                              report_body=body)
            check(f"a passing case is not a passing run ({name})",
                  proc.returncode != 0 and "GH-CALLED: release" not in log,
                  f"{proc.returncode} {log}")
        proc, log, notes = ws.run_publish(tag="v0.42.0-d3d12-0.2",
                                          version="0.42.0-d3d12-0.2",
                                          report_body="{" + cases % "true" + ', "passed": true}')
        check("a passing run is published", proc.returncode == 0
              and "WARP acceptance matrix passed" in notes,
              proc.stdout + proc.stderr)
        check("no display timing without measurements",
              "Display timing" not in notes, notes[:600])

        # 16. Bad or meaningless measurements do not stop a release, but the notes
        #     must not hide them.
        proc, log, notes = ws.run_publish(
            tag="v0.42.0-d3d12-0.2", version="0.42.0-d3d12-0.2",
            report_body='{"passed": true, "display_timing": ['
                        '{"name": "display-timing-a", "verdict": "ok"}, '
                        '{"name": "display-timing-b", "verdict": "failed"}, '
                        '{"name": "display-timing-c", "verdict": "inconclusive"}]}')
        check("measurements are published", proc.returncode == 0 and
              "1 ok (a); 1 failed (b); 1 inconclusive (c)." in notes,
              proc.stdout + proc.stderr + notes[:800])

    if FAILURES:
        print(f"{len(FAILURES)} check(s) failed: {', '.join(FAILURES)}")
        return 1
    print("all publish-release behavioral checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
