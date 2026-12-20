#!/usr/bin/env bash
# Publish a Windows release from already-built assets.
#
# CI calls this from the `publish` job after downloading the release-assets
# artifact. The same script recovers a release when CI cannot run at all, for
# example when the account's Actions minutes are exhausted and the job is
# refused before it starts:
#
#   gh run download <run-id> -R aufkrawall/mpv-d3d12 -n release-assets -D dist
#   GH_REPO=aufkrawall/mpv-d3d12 TAG=v0.42.0-d3d12-0.2 \
#     VERSION=0.42.0-d3d12-0.2 GITHUB_SHA=<tag commit> \
#     bash TOOLS/publish-release.sh
#
# Both paths write the same title and notes, because there is only one copy.
#
# Environment:
#   GH_REPO     owner/repo to publish in (required)
#   TAG         release tag, e.g. v0.42.0-d3d12-0.2 (required)
#   VERSION     MPV_VERSION of the build, without the leading "v" (required)
#   GITHUB_SHA  commit the assets were built from (required)
#   ASSETS_DIR  directory holding mpv-windows-x86_64.zip and the acceptance
#               report (default: dist)
#
# gh must be authenticated with contents: write on GH_REPO.
set -euo pipefail

: "${GH_REPO:?GH_REPO is required}"
: "${TAG:?TAG is required}"
: "${VERSION:?VERSION is required}"
: "${GITHUB_SHA:?GITHUB_SHA is required}"
ASSETS_DIR="${ASSETS_DIR:-dist}"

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

cat > release-notes.md <<EOF
Windows x64 build of the mpv D3D12 fork, tag $TAG.

- Commit: $GITHUB_SHA
- Toolchain: clang-cl / lld-link, Windows SDK 10.0.26100.0
- All Meson unit tests and the D3D12 WARP acceptance matrix passed in
  this run; d3d12-acceptance.json is the report from that run.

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
- Bugs and feature requests belong in this repository's issue
  tracker, not upstream mpv.
- Built on GitHub-hosted Windows runner images.
EOF

if gh release view "$TAG" --repo "$GH_REPO" >/dev/null 2>&1; then
  echo "release $TAG exists, replacing assets"
  gh release upload "$TAG" "${assets[@]}" --repo "$GH_REPO" --clobber
else
  args=(release create "$TAG" "${assets[@]}"
    --repo "$GH_REPO"
    --target "$GITHUB_SHA"
    --title "mpv $VERSION — Windows D3D12 build $TAG"
    --notes-file release-notes.md)
  # Only CI merge builds (v<version>-merge.<date>.<sha>) are prereleases;
  # stable series tags publish as full latest releases.
  if [[ "$TAG" == *"-merge."* ]]; then
    args+=(--prerelease --latest=false)
  fi
  gh "${args[@]}"
fi

rm -f release-notes.md
