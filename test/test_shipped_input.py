#!/usr/bin/env python3
"""Guard the shipped input bindings against drift.

``etc/input-d3d12.conf`` is what release archives install as ``mpv\\input.conf``.
A typo there stays invisible until playback: mpv only complains when the binding
is pressed (or at input-init time, which no headless gate reads). So pin the
exact binding set here instead of relying on a runtime check.

The file must:
  * contain exactly the wheel-volume bindings (mpv's own default) and the range
    conversion cycle,
  * not reference anything the archive does not carry (scripts, shader hooks,
    ``~~/`` paths) - those would fail on the user's machine, not CI,
  * keep every command a valid mpv command/property pair of the expected shape.

The built-in bindings (``etc/input.conf``, whose lines the binary uncomments
and activates) must in turn stay those of mpv: anything this fork wants to
change belongs into the shipped file, not into the binary.
"""

import pathlib
import re
import sys

EXPECTED = {
    "WHEEL_UP": "add volume 2",
    "WHEEL_DOWN": "add volume -2",
    "L": "cycle-values video-range-conversion no full-to-limited "
         "limited-to-full limited-to-full-2x",
}

# The built-in bindings of the same keys, as they are in mpv.
BUILTIN = {
    "WHEEL_UP": "add volume 2",
    "WHEEL_DOWN": "add volume -2",
    "L": "cycle-values loop-file inf no",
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


def builtin_bindings(text: str) -> dict[str, str]:
    # Same rule as mp_input_load_config(): everything but "# " is a binding.
    result = {}
    for line in text.splitlines():
        line = line.removeprefix("#")
        if not line.strip() or line.startswith(" "):
            continue
        parts = line.split(maxsplit=1)
        if len(parts) == 2:
            result[parts[0]] = " ".join(parts[1].split(" #")[0].split())
    return result


def main() -> int:
    etc = pathlib.Path(__file__).resolve().parent.parent / "etc"
    path = etc / "input-d3d12.conf"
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

    builtin_text = (etc / "input.conf").read_text(encoding="utf-8")
    builtin = builtin_bindings(builtin_text)
    for key, command in BUILTIN.items():
        if builtin.get(key) != command:
            failures.append(f"built-in binding {key}: got {builtin.get(key)!r}, "
                            f"mpv has {command!r}")
    if "video-range-conversion" in builtin_text:
        failures.append("etc/input.conf binds an option that only this fork has")

    for line in failures:
        print(f"input-conf: {line}")
    if failures:
        return 1

    print(f"input-conf: {path.name} pins {len(EXPECTED)} bindings")
    return 0


if __name__ == "__main__":
    sys.exit(main())
