#!/usr/bin/env python3
"""Guard the shipped input bindings against drift.

``etc/input-d3d12.conf`` is what release archives install as ``mpv\\input.conf``.
A typo there stays invisible until playback: mpv only complains when the binding
is pressed (or at input-init time, which no headless gate reads). So pin the
exact binding set here instead of relying on a runtime check.

The file must:
  * contain exactly the wheel-volume bindings (the one shipped deviation from
    mpv's built-in wheel seeking),
  * not reference anything the archive does not carry (scripts, shader hooks,
    ``~~/`` paths) - those would fail on the user's machine, not CI,
  * keep every command a valid mpv command/property pair of the expected shape.
"""

import pathlib
import re
import sys

EXPECTED = {
    "WHEEL_UP": "add volume 2",
    "WHEEL_DOWN": "add volume -2",
}

# Substrings that would bind something the release archive does not ship.
FORBIDDEN = ("~~/", "script-binding", "glsl-shaders", "script-message",
             "loadfile", "run ")


def binding_lines(text: str) -> list[str]:
    return [
        line.strip() for line in text.splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    ]


def bindings(text: str) -> dict[str, str]:
    result = {}
    for line in binding_lines(text):
        parts = re.split(r"\s+", line, maxsplit=1)
        if len(parts) != 2:
            raise ValueError(f"binding without a command: {line!r}")
        key, command = parts[0].upper(), " ".join(parts[1].split())
        if key in result:
            raise ValueError(f"duplicate binding for {key}")
        result[key] = command
    return result


def main() -> int:
    path = pathlib.Path(__file__).resolve().parent.parent / "etc" / "input-d3d12.conf"
    text = path.read_text(encoding="utf-8")
    failures = []

    try:
        got = bindings(text)
    except ValueError as exc:
        print(f"input-conf: {exc}")
        return 1

    if got != EXPECTED:
        for key in sorted(set(got) | set(EXPECTED)):
            if got.get(key) != EXPECTED.get(key):
                failures.append(
                    f"binding {key}: got {got.get(key)!r}, "
                    f"expected {EXPECTED.get(key)!r}")

    for needle in FORBIDDEN:
        if any(needle in line for line in binding_lines(text)):
            failures.append(f"references {needle!r}, which the archive does not ship")

    for line in failures:
        print(f"input-conf: {line}")
    if failures:
        return 1

    print(f"input-conf: {path.name} pins {len(EXPECTED)} bindings")
    return 0


if __name__ == "__main__":
    sys.exit(main())
