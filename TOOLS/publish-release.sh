#!/usr/bin/env bash
# Publish a Windows release from already-built assets.
#
# The default release path builds locally (`python build-release.py --release`,
# which writes dist/mpv-windows-x86_64.zip and dist/d3d12-acceptance.json) and
# then calls this script. The workflow's `publish` job calls the same script
# after downloading the release-assets artifact when a release is built on
# GitHub instead, and it recovers a release when CI could not run at all, for
# example when the account's Actions minutes are exhausted and the job is
# refused before it starts:
#
#   gh run download <run-id> -R aufkrawall/mpv-d3d12 -n release-assets -D dist
#   GH_REPO=aufkrawall/mpv-d3d12 TAG=v0.42.0-d3d12-0.2 \
#     VERSION=0.42.0-d3d12-0.2 GITHUB_SHA=<tag commit> \
#     bash TOOLS/publish-release.sh
#
# Every path writes the same title and notes, because there is only one copy.
# An existing release gets its assets uploaded first (--clobber), and only
# then its title and notes updated (a draft is published with --draft=false,
# Latest moved last), so an upload failure can never leave a published
# release without assets or move Latest prematurely. A `gh release view`
# failure that is not "release not found" (auth/network) aborts instead of
# being treated as absence, which could create a duplicate release.
#
# Environment:
#   GH_REPO     owner/repo to publish in (required)
#   TAG         release tag, e.g. v0.42.0-d3d12-0.2 (required)
#   VERSION     MPV_VERSION of the build, without the leading "v" (required)
#   GITHUB_SHA  commit the assets were built from (required)
#   ASSETS_DIR  directory holding mpv-windows-x86_64.zip and the acceptance
#               report (default: dist)
#   BUILD_HOST  what the notes state the archive was built on (default: the
#               GitHub-hosted runner images; a local release passes its own)
#
# gh must be authenticated with contents: write on GH_REPO.
set -euo pipefail

: "${GH_REPO:?GH_REPO is required}"
: "${TAG:?TAG is required}"
: "${VERSION:?VERSION is required}"
: "${GITHUB_SHA:?GITHUB_SHA is required}"
ASSETS_DIR="${ASSETS_DIR:-dist}"
# The notes must state where the archive was actually built: the local default
# passes its own value, the fallback workflow passes the runner image.
BUILD_HOST="${BUILD_HOST:-GitHub-hosted Windows runner images}"

archive="$ASSETS_DIR/mpv-windows-x86_64.zip"
report="$ASSETS_DIR/d3d12-acceptance.json"

if [[ ! -f "$archive" ]]; then
  echo "missing release archive: $archive" >&2
  exit 1
fi

assets=("$archive")
if [[ -f "$report" ]]; then
  assets+=("$report")
else
  echo "warning: $report is missing; publishing without the acceptance report" >&2
fi

# The notes may only claim a passing matrix when the attached report says so.
# A report that exists but recorded failures is not evidence of a pass, and
# publishing it needs a deliberate override so a red run cannot slip out
# behind a file-existence check. The verdict is the top-level "passed" key:
# every single case has one as well, so searching the text for the key finds a
# passing case in a failed run.
find_python() {
  local candidate
  for candidate in python python3 py; do
    # The Microsoft Store aliases exist on PATH, but fail when they are run.
    if "$candidate" -c 'import json' >/dev/null 2>&1; then
      echo "$candidate"
      return 0
    fi
  done
  return 1
}

report_passes() {
  "$python_exe" -c '
import json, sys
try:
    with open(sys.argv[1], encoding="utf-8") as f:
        report = json.load(f)
except (OSError, ValueError) as exc:
    sys.exit(f"error: cannot read the acceptance report: {exc}")
sys.exit(0 if isinstance(report, dict) and report.get("passed") is True else 1)
' "$1"
}

report_passed=false
if [[ -f "$report" ]]; then
  if ! python_exe="$(find_python)"; then
    echo "error: Python is required to read $report" >&2
    exit 1
  fi
  if report_passes "$report"; then
    report_passed=true
  elif [[ "${ALLOW_FAILED_ACCEPTANCE:-0}" != "1" ]]; then
    echo "error: $report does not record a passing matrix (passed: false);" >&2
    echo "       refusing to publish a red acceptance run. Fix the run, or set" >&2
    echo "       ALLOW_FAILED_ACCEPTANCE=1 to publish it with honest notes." >&2
    exit 1
  else
    echo "warning: publishing a report that does not record a passing matrix" >&2
  fi
fi

# The report also has measurements that depend on the display and on what else the
# machine was doing. The notes tell the results apart, including those that say
# nothing.
timing=""
if [[ -f "$report" ]]; then
  timing="$("$python_exe" -c '
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    entries = json.load(f).get("display_timing") or []
parts = []
for verdict in ("ok", "failed", "inconclusive"):
    names = [str(e.get("name", "")).removeprefix("display-timing-")
             for e in entries if e.get("verdict") == verdict]
    if names:
        parts.append(f"{len(names)} {verdict} (" + ", ".join(names) + ")")
print("; ".join(parts))
' "$report" | tr -d '\r')"
fi

# Notes go to a temp file that the trap removes on any exit path; writing them
# next to the script would leave a stray release-notes.md in the checkout.
notes_file="$(mktemp)"
err_file="$(mktemp)"
trap 'rm -f "$notes_file" "$err_file"' EXIT

{
  cat <<EOF
Windows x64 build of the mpv D3D12 fork, tag $TAG.

- Commit: $GITHUB_SHA
- Toolchain: clang-cl / lld-link, Windows SDK 10.0.26100.0
EOF
  # The acceptance claim is only made when the attached report records a
  # passing matrix; a report that exists but failed gets its own paragraph.
  if [[ "$report_passed" == true ]]; then
    cat <<'EOF'
- All Meson unit tests and the D3D12 WARP acceptance matrix passed in
  this run; d3d12-acceptance.json is the report from that run.
EOF
  elif [[ -f "$report" ]]; then
    cat <<'EOF'
- The attached d3d12-acceptance.json does NOT record a passing matrix;
  its per-case results are the evidence for this build.
EOF
  else
    cat <<'EOF'
- No acceptance report was attached to these assets, so the test and
  WARP acceptance status of this build is not evidenced here.
EOF
  fi
  if [[ -n "$timing" ]]; then
    echo "- Display timing, measured on the build machine and no condition for a"
    echo "  release: $timing."
  fi
  cat <<'EOF'

## How to run

Unpack mpv-windows-x86_64.zip anywhere and start mpv.exe or mpv.com.
Nothing has to be installed: the CRT is static and every dependency is
linked in. mpv\mpv.conf and mpv\input.conf in the archive are the
shipped configuration; a config in %APPDATA%\mpv overrides them and
deleting mpv\mpv.conf gives vanilla mpv behavior.

Requires Windows 10/11 x64 with a D3D12-capable GPU driver. The binary
is not Authenticode-signed, so SmartScreen warns on first launch.

## Notes

- Changes since the previous tag: CHANGELOG.md in the repository.
- What is verified and what is still pending hardware validation: the
  Validation status section of README.md.
- Pull requests are the supported way to contribute; bug reports are
  not processed by the maintainer (see DOCS/contribute.md). Defects
  that reproduce on vanilla mpv belong to upstream mpv.
EOF
  # Provenance in its own heredoc because the block above must stay literal:
  # it carries %APPDATA%, backslashes and $ nothing should expand.
  cat <<EOF
- Built on $BUILD_HOST.
EOF
} > "$notes_file"

title="mpv $VERSION — Windows D3D12 build $TAG"

# Distinguish "release absent" from view failures (auth/network): only a
# genuine not-found takes the create path; anything else aborts rather than
# risking a duplicate create against an existing release.
exists=0
is_draft=false
if is_draft="$(gh release view "$TAG" --repo "$GH_REPO" --json isDraft --jq '.isDraft' 2>"$err_file")"; then
  exists=1
elif grep -qi 'release not found' "$err_file"; then
  exists=0
else
  echo "error: cannot inspect release $TAG on $GH_REPO; refusing to guess:" >&2
  cat "$err_file" >&2
  exit 1
fi

if [[ "$exists" == 1 ]]; then
  echo "release $TAG exists (draft=$is_draft); uploading assets first, then updating title/notes"
  # Assets first: an upload failure must leave a draft unpublished and must
  # not move Latest before the assets are in place. Title/notes and the
  # draft/latest flags are applied last.
  gh release upload "$TAG" "${assets[@]}" --repo "$GH_REPO" --clobber
  edit_args=(release edit "$TAG"
    --repo "$GH_REPO"
    --title "$title"
    --notes-file "$notes_file"
    --draft=false)
  # Same stable vs -merge. distinction as on create: only CI merge builds
  # are prereleases and never marked latest.
  if [[ "$TAG" == *"-merge."* ]]; then
    edit_args+=(--prerelease --latest=false)
  else
    edit_args+=(--latest)
  fi
  gh "${edit_args[@]}"
else
  args=(release create "$TAG" "${assets[@]}"
    --repo "$GH_REPO"
    --target "$GITHUB_SHA"
    --title "$title"
    --notes-file "$notes_file")
  # Only CI merge builds (v<version>-merge.<date>.<sha>) are prereleases;
  # stable series tags publish as full latest releases.
  if [[ "$TAG" == *"-merge."* ]]; then
    args+=(--prerelease --latest=false)
  fi
  gh "${args[@]}"
fi
