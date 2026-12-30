#!/usr/bin/env python3
"""Run deterministic D3D12 gpu-next renderer acceptance checks.

The default ``warp`` mode needs no media assets and is suitable for Windows CI.
``hardware`` additionally verifies native D3D12VA on one or more supplied
samples. ``full`` adds timed quality-profile runs and enforces the playback
budget recorded by TOOLS/lua/d3d12-benchmark.lua.

The functional cases must not depend on the speed of the machine: they check what
happens and in which order, and each one runs until the log has everything it needs.
Timeouts only end cases that hang. Whatever needs real time, such as the rate of the
presents, is a separate measurement that is reported but does not decide the result
(see display_timing_cases()).

In warp mode the display is simulated (--d3d12-test-display), so the monitor and the
graphics driver do not matter. The windows are on a desktop that is never shown
(TOOLS/hidden_desktop.py), except for the benchmarks and with --show-windows.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable, Iterable
import concurrent.futures
import ctypes
import dataclasses
import json
import math
import os
from pathlib import Path
import re
import shlex
import signal
import struct
import subprocess
import sys
import threading
import time


SCHEMA_VERSION = 1
# Set for the process that runs on the hidden desktop.
HIDDEN_DESKTOP_ENV = "MPV_ACCEPTANCE_HIDDEN_DESKTOP"
# Cases that need the native zero-copy hwdec path *and* playback smooth enough
# to keep frames pending in the ahead-of-time prepare. See ensure_hwdec_sample.
HWDEC_SMOOTH_CASES = frozenset({"frame-gen-prepare-zero-copy", "range-conversion-hooks"})
HWDEC_RIFE_CASES = frozenset({"frame-gen-rife"})
HWDEC_DEINTERLACE_CASES = frozenset({
    "deinterlace-auto-tff", "deinterlace-auto-bff",
    "deinterlace-gpu-bwdif", "deinterlace-progressive-passthrough",
    "deinterlace-auto-release-state", "deinterlace-parity-mode-state",
})
D3D11VA_POOL_CASES = frozenset({
    "d3d11va-h264-pool-toggle", "d3d11va-h264-heavy-budget",
    "d3d11va-h264-max-refs",
})
DEFAULT_FORBIDDEN = (
    r"DXGI_ERROR_DEVICE_(?:REMOVED|RESET|HUNG)",
    r"\bDevice removed\b",
    r"After Direct3D 12 error:",
    r"After D3D12 command submission:",
    r"After D3D12 pass run:",
    r"Before D3D12 device destruction:",
)

# Shipped configuration, sourced from etc/mpv-d3d12.conf. Every case and
# benchmark run injects this file (translated to command-line options right
# after --no-config), so the automatic tests exercise exactly the configuration
# that release archives ship as mpv\mpv.conf (the Windows "global" config
# layer). The compiled-in
# defaults are vanilla mpv master (guarded by VANILLA_DEFAULT_EXPECTED below);
# this manifest guards the shipped config file itself: a typo or a drift in
# the file fails the run before any case starts.
SHIPPED_DEFAULTS = "etc/mpv-d3d12.conf"

SHIPPED_DEFAULT_EXPECTED = {
    "vo": "gpu-next",
    "hwdec": "d3d12va",
    "gpu-api": "d3d12",
    "d3d12-vrr": "auto",
    "d3d12-vrr-focus-only": "yes",
    "d3d12-vrr-pause-refresh": "auto",
    "priority": "abovenormal",
    "hwdec-codecs": "all",
    "deinterlace": "auto",
    "deband": "yes",
    "dither-depth": "auto",
    "temporal-dither": "yes",
    "icc-profile-auto": "yes",
    "sdr-in-hdr-transfer": "auto",
    "sigmoid-upscaling": "yes",
    "linear-downscaling": "yes",
    "correct-downscaling": "yes",
    "cscale": "ewa_lanczos",
    "scale": "ewa_lanczos",
    "dscale": "ewa_lanczos",
    "dscale-blur": "0.981251",
    "video-sync": "display-resample",
    "interpolation": "yes",
    "tscale": "sphinx",
    "tscale-blur": "0.65",
    "scale-antiring": "0.6",
    "cscale-antiring": "0.6",
    "dscale-antiring": "0.6",
    "hdr-peak-percentile": "99.995",
    "allow-delayed-peak-detect": "no",
    "hdr-peak-rise-rate": "25",
    "hdr-peak-fall-rate": "10",
    "hdr-scene-cut-spatial": "0.35",
    "hdr-contrast-recovery": "0.1",
    "swapchain-depth": "6",
    "vd-queue-enable": "yes",
    "vd-queue-max-samples": "8",
    "video-start-prefill": "auto",
    "video-start-prefill-wait": "0.25",
    "perfprofiling": "no",
}

# Renderer options (as recorded by TOOLS/lua/d3d12-benchmark.lua) that must
# match the shipped defaults in the benchmark profiles.
SHIPPED_DEFAULT_RENDERER = {
    "scale": "ewa_lanczos",
    "cscale": "ewa_lanczos",
    "dscale": "ewa_lanczos",
    "scale_antiring": 0.6,
    "cscale_antiring": 0.6,
    "dscale_antiring": 0.6,
    "video_sync": "display-resample",
    "interpolation": "yes",
    "tscale": "sphinx",
}


def extra_mpv_args() -> list[str]:
    """Extra options appended to every mpv invocation (debugging hook).

    Set ``D3D12_ACCEPTANCE_EXTRA_MPV_ARGS`` (space-separated) to inject
    options into every case and benchmark, e.g. for window or logging
    experiments. Defaults to empty: mpv test windows open normally on the
    working desktop with forced foreground/focus.
    """
    raw = os.environ.get("D3D12_ACCEPTANCE_EXTRA_MPV_ARGS", "")
    return shlex.split(raw) if raw.strip() else []


def shipped_default_args(repo: Path) -> list[str]:
    """Translate etc/mpv-d3d12.conf into command-line options.

    The file is a flat list of option lines (no profiles), so mapping each
    non-comment line to ``--key=value`` (bare options become ``--key=yes``,
    matching mpv config semantics for boolean flags) is lossless and keeps
    the exact option set visible in the JSON report.
    """
    path = repo / SHIPPED_DEFAULTS
    if not path.is_file():
        raise FileNotFoundError(f"shipped defaults missing: {path}")
    args = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        key, sep, value = line.partition("=")
        key = key.strip()
        if not key:
            continue
        args.append(f"--{key}={value.strip()}" if sep else f"--{key}=yes")
    return args


def shipped_default_errors(repo: Path) -> list[str]:
    """Validate the shipped defaults against the expected manifest."""
    path = repo / SHIPPED_DEFAULTS
    if not path.is_file():
        return [f"shipped defaults missing: {path}"]
    parsed = {}
    for arg in shipped_default_args(repo):
        key, value = arg[2:].split("=", 1)
        parsed[key] = value
    failures = [
        f"shipped default {key!r} is {parsed.get(key)!r}, "
        f"expected {expected!r}"
        for key, expected in SHIPPED_DEFAULT_EXPECTED.items()
        if parsed.get(key) != expected
    ]
    for key in sorted(set(parsed) - set(SHIPPED_DEFAULT_EXPECTED)):
        failures.append(f"shipped default {key!r} is missing from "
                        "SHIPPED_DEFAULT_EXPECTED")
    return failures


# Compiled-in defaults must match vanilla mpv master: with no config file
# anywhere the binary behaves like vanilla mpv, and the customized D3D12
# configuration comes only from the shipped mpv\mpv.conf (etc/mpv-d3d12.conf,
# guarded by SHIPPED_DEFAULT_EXPECTED above). Sentinel options covering every
# reverted default area; values verified against `mpv --no-config
# --list-options` on a build whose compiled defaults match vanilla master.
VANILLA_DEFAULT_EXPECTED = {
    "vo": "",
    "hwdec": "no",
    "hwdec-codecs": "h264,vc1,hevc,vp8,vp9,av1,prores,prores_raw,ffv1,dpx,apv",
    "gpu-api": "",
    "gpu-context": "",
    "video-sync": "audio",
    "deinterlace": "no",
    "deinterlace-field-parity": "auto",
    "swapchain-depth": "2",
    "deband": "no",
    "dither-depth": "auto",
    "temporal-dither": "no",
    "interpolation": "no",
    "scale": "lanczos",
    "cscale": "",
    "dscale": "hermite",
    "tscale": "oversample",
    "scale-antiring": "0",
    "cscale-antiring": "0",
    "dscale-antiring": "0",
    "dscale-blur": "0",
    "tscale-blur": "0",
    "correct-downscaling": "yes",
    "linear-downscaling": "yes",
    "sigmoid-upscaling": "yes",
    "icc-profile-auto": "no",
    "vd-queue-enable": "no",
    "vd-queue-max-samples": "50",
    "perfprofiling": "no",
    "video-start-prefill": "no",
    "video-start-prefill-wait": "0",
    "hdr-peak-percentile": "0",
    "hdr-peak-rise-rate": "0",
    "hdr-peak-fall-rate": "0",
    "hdr-scene-cut-spatial": "0",
    "hdr-contrast-recovery": "0",
    "allow-delayed-peak-detect": "no",
    "sdr-in-hdr-transfer": "auto",
    "video-range-conversion": "no",
    "d3d12-adapter": "",
    "d3d12-warp": "auto",
    "d3d12-feature-level": "11_0",
    "d3d12-sync-interval": "1",
    "d3d12-output-format": "auto",
    "d3d12-output-csp": "auto",
    "d3d12-output-mode": "auto",
    "d3d12-dxil": "no",
    "d3d12-vrr": "no",
    "d3d12-vrr-focus-only": "yes",
    "d3d12-vrr-min-rate": "0",
    "d3d12-vrr-pause-refresh": "auto",
    "d3d12-vrr-report": "no",
    "d3d12-test-display": "0",
    "d3d12-test-display-vrr": "no",
    "d3d12-test-display-dynamic": "0",
    "frame-gen": "no",
    "frame-gen-backend": "shader",
    "frame-gen-threshold": "0.01",
    "frame-gen-max-ratio": "3",
    "frame-gen-model": "",
    "frame-gen-ort-runtime": "",
    "frame-gen-flow-scale": "1",
    "frame-gen-flow-div": "1",
    "frame-gen-governor": "yes",
    "frame-gen-budget": "0.5",
    "frame-gen-validate": "",
    "frame-gen-benchmark": "",
}


def default_value_matches(actual: str, expected: str) -> bool:
    """Compare option defaults without depending on list-options precision."""
    if actual == expected:
        return True
    try:
        # --list-options prints floats with reduced precision (for example
        # 0.981251 -> 0.9813). Accept that rounding, but not a real change.
        return math.isclose(float(actual), float(expected),
                            rel_tol=1e-4, abs_tol=1e-6)
    except (TypeError, ValueError):
        return False


def vanilla_default_errors(mpv: Path) -> list[str]:
    r"""The compiled-in option defaults must match vanilla mpv master.

    The customized D3D12 configuration is no longer baked into the binary; it
    ships as mpv\mpv.conf in release archives (etc/mpv-d3d12.conf, guarded by
    SHIPPED_DEFAULT_EXPECTED). A plain ``mpv --no-config`` run must therefore
    show vanilla defaults - compare ``--list-options`` defaults against the
    vanilla sentinel manifest.
    """
    try:
        proc = subprocess.run(
            [str(mpv), "--no-config", "--list-options"],
            capture_output=True, text=True, encoding="utf-8",
            errors="replace", timeout=600,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        return [f"could not query code defaults: {exc}"]
    defaults = {}
    for line in proc.stdout.splitlines():
        if not line.startswith(" --"):
            continue
        m = re.search(r"^ --([a-z0-9-]+)\b.*\(default: (.*?)\)(?:\s*\[[^\]]*\])?\s*$", line)
        if m:
            defaults[m.group(1)] = m.group(2)
    failures = []
    for key, expected in VANILLA_DEFAULT_EXPECTED.items():
        actual = defaults.get(key)
        if actual is None:
            failures.append(f"vanilla default for {key!r} was not reported")
            continue
        if not default_value_matches(actual, expected):
            failures.append(f"vanilla default {key!r} is {actual!r}, "
                            f"expected {expected!r}")
    return failures


# The display of the functional WARP cases. Neither the monitor nor the graphics driver
# or the compositor are involved, so the result is the same on each machine.
SIMULATED_DISPLAY = ("--d3d12-test-display=144", "--d3d12-test-display-vrr=yes")


def renderer_option_failures(renderer: object,
                             expected: dict[str, object]) -> list[str]:
    """Compare a benchmark renderer-option snapshot against expectations."""
    if not isinstance(renderer, dict):
        return ["missing renderer option snapshot"]
    failures = []
    for option_name, expected_value in expected.items():
        actual = renderer.get(option_name)
        if isinstance(expected_value, float):
            if isinstance(actual, (str, int, float)):
                try:
                    matches = abs(float(actual) - expected_value) < 1e-6
                except ValueError:
                    matches = False
            else:
                matches = False
        else:
            matches = actual == expected_value
        if not matches:
            failures.append(
                f"renderer option {option_name} is {actual!r}, "
                f"expected {expected_value!r}",
            )
    return failures


@dataclasses.dataclass(frozen=True)
class TestCase:
    name: str
    options: tuple[str, ...] = ()
    required: tuple[str, ...] = ()
    required_any: tuple[tuple[str, ...], ...] = ()
    forbidden: tuple[str, ...] = ()
    post_check: Callable[[str], tuple[bool, list[str]]] | None = None
    scale_direction: str | None = None
    vo: str = "gpu-next"
    # Show at least this many frames. The case goes on after that until the log
    # has everything it needs. None leaves the end to the script of the case.
    frames: int | None = 12
    # Cases that only have meaning on the native zero-copy hwdec path (the
    # ahead-of-time prepare pipeline never runs for software frames), so they
    # are skipped in WARP mode instead of failing there.
    hardware_only: bool = False
    # Cases run muted by default (audio is irrelevant to the renderer and an
    # audio device is not guaranteed on a runner). A case that measures A/V
    # behavior opts back in.
    audio: bool = False
    # Replaces the harness-wide --msg-level. Must keep the levels the shared
    # required patterns depend on (cplayer/vd/vo-gpu-next info).
    msg_level: str | None = None
    # Per-case media override; None plays the shared feature-matrix sample.
    media: Path | None = None
    # Native decoder and VO pixel format required in hardware mode.
    hardware_hwdec: str = "d3d12va"
    hardware_pixel_format: str = "d3d12"
    # Diagnostic cases may validate an explicit hwdec initialization rejection.
    allow_hwdec_rejection: bool = False
    # Host conditions that make a case unobservable instead of failed, as
    # (regex, reason) pairs matched against the case log. A match records the
    # case as skipped with the reason and the matched evidence in the report -
    # never as a silent pass - so the evidence says why it could not run. Used
    # by d3d12-vrr-auto-stated-range-gate: it verifies that a declared VRR rate
    # becomes real present spacing, which cannot be observed when the display
    # driver refuses to vary the refresh rate for this application at all.
    environment_skip: tuple[tuple[str, str], ...] = ()
    # Needs the simulated display of the WARP mode.
    simulated_only: bool = False
    # Measures real time, see display_timing_cases(). The post_check sees one run of
    # the given length, instead of being given the time to become true.
    measurement: bool = False
    # Only means something if the window is really on the screen.
    needs_screen: bool = False


def slug(value: str) -> str:
    value = re.sub(r"[^A-Za-z0-9_.-]+", "-", value).strip("-.")
    return value or "sample"


def process_cpu_metrics(proc: subprocess.Popen[str],
                        duration: float) -> dict[str, float] | None:
    """Read exact child CPU time while its Windows process handle is valid."""
    if sys.platform != "win32" or not hasattr(proc, "_handle"):
        return None

    from ctypes import wintypes

    class FileTime(ctypes.Structure):
        _fields_ = (("low", wintypes.DWORD), ("high", wintypes.DWORD))

    creation = FileTime()
    exit_time = FileTime()
    kernel = FileTime()
    user = FileTime()
    get_process_times = ctypes.windll.kernel32.GetProcessTimes
    get_process_times.argtypes = (
        wintypes.HANDLE,
        ctypes.POINTER(FileTime),
        ctypes.POINTER(FileTime),
        ctypes.POINTER(FileTime),
        ctypes.POINTER(FileTime),
    )
    get_process_times.restype = wintypes.BOOL
    if not get_process_times(
        wintypes.HANDLE(int(proc._handle)),
        ctypes.byref(creation), ctypes.byref(exit_time),
        ctypes.byref(kernel), ctypes.byref(user),
    ):
        return None

    def seconds(value: FileTime) -> float:
        return ((value.high << 32) | value.low) / 10_000_000.0

    kernel_seconds = seconds(kernel)
    user_seconds = seconds(user)
    total_seconds = kernel_seconds + user_seconds
    logical_cpus = max(os.cpu_count() or 1, 1)
    denominator = max(duration, 1e-9)
    return {
        "kernel_seconds": kernel_seconds,
        "user_seconds": user_seconds,
        "total_seconds": total_seconds,
        # 100 percent means one logical CPU was busy for the whole run. This
        # can exceed 100 for a multithreaded process.
        "one_core_percent": 100.0 * total_seconds / denominator,
        "machine_capacity_percent": (
            100.0 * total_seconds / (denominator * logical_cpus)
        ),
        "logical_cpu_count": float(logical_cpus),
    }


def run_process(command: list[str], timeout: float,
                poll: Callable[[], None] | None = None) -> tuple[
        int | None, bool, str, float, dict[str, float] | None]:
    """Run a command and capture its output, with a hard per-run timeout.

    On Windows, `mpv.com` is a console wrapper that spawns `mpv.exe` as a
    child process. Killing only the wrapper leaves the player alive and
    holding the capture pipes, so the whole process tree must be terminated on
    timeout. `poll` is called regularly while the command is running.
    """
    started = time.monotonic()
    proc = subprocess.Popen(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    chunks: list[str] = []
    reader = threading.Thread(
        target=lambda: chunks.extend(iter(lambda: proc.stdout.read(65536), "")),
        daemon=True)
    reader.start()
    timed_out = False
    while True:
        try:
            proc.wait(timeout=0.1)
            break
        except subprocess.TimeoutExpired:
            pass
        if time.monotonic() - started > timeout:
            timed_out = True
            kill_process_tree(proc.pid)
            try:
                proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            break
        if poll:
            poll()
    duration = time.monotonic() - started
    reader.join(timeout=60)
    cpu = process_cpu_metrics(proc, duration)
    return proc.returncode, timed_out, "".join(chunks), duration, cpu


def kill_process_tree(pid: int) -> None:
    """Terminate a process and all of its descendants."""
    if os.name == "nt":
        subprocess.run(
            ["taskkill", "/PID", str(pid), "/T", "/F"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
        return
    try:
        os.killpg(os.getpgid(pid), signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass


def write_y4m(path: Path, width: int = 320, height: int = 180,
              frames: int = 48) -> None:
    """Generate a deterministic 24 fps 4:2:0 source without external tools."""
    cw, ch = (width + 1) // 2, (height + 1) // 2

    def moving(size: int) -> list[bytes]:
        # Adds the offset of a frame to each value of a plane.
        return [bytes(16 + (v + offset) % size if v < size else 0
                      for v in range(256)) for offset in range(size)]

    y_tables, c_tables = moving(220), moving(224)
    y_plane = bytes((x * 137 // width + y * 83 // height) % 220
                    for y in range(height) for x in range(width))
    u_plane = bytes((x * 101 // cw) % 224 for _ in range(ch) for x in range(cw))
    v_plane = bytes((y * 149 // ch) % 224 for y in range(ch) for _ in range(cw))
    with path.open("wb") as stream:
        stream.write(
            f"YUV4MPEG2 W{width} H{height} F24:1 Ip A1:1 "
            "C420jpeg XCOLORRANGE=LIMITED\n".encode("ascii"),
        )
        for frame in range(frames):
            stream.write(b"FRAME\n")
            stream.write(y_plane.translate(y_tables[frame * 3 % 220]))
            stream.write(u_plane.translate(c_tables[frame * 5 % 224]))
            stream.write(v_plane.translate(c_tables[frame * 7 % 224]))


def y4m_stream(stream, width: int, height: int, fps: int,
               frames: int) -> None:
    """Deterministic 4:2:0 source at an arbitrary frame rate.

    Same pattern as `write_y4m`, but the per-frame animation is a constant
    offset, so each plane is a `bytes.translate` of a precomputed base instead
    of a Python loop over every pixel. That matters here: the frame counts this
    is used with are ~25x higher, and the naive generator would add minutes to
    every acceptance run.
    """
    cw, ch = (width + 1) // 2, (height + 1) // 2
    base_y = bytes(
        (x * 137 // width + y * 83 // height) % 220
        for y in range(height) for x in range(width)
    )
    base_u = bytes((x * 101 // cw) % 224 for _ in range(ch) for x in range(cw))
    base_v = bytes((y * 149 // ch) % 224 for y in range(ch) for _ in range(cw))
    stream.write(
        f"YUV4MPEG2 W{width} H{height} F{fps}:1 Ip A1:1 "
        "C420jpeg XCOLORRANGE=LIMITED\n".encode("ascii"),
    )
    for frame in range(frames):
        ty = bytes(16 + ((v + frame * 3) % 220) for v in range(256))
        tu = bytes(16 + ((v + frame * 5) % 224) for v in range(256))
        tv = bytes(16 + ((v + frame * 7) % 224) for v in range(256))
        stream.write(b"FRAME\n")
        stream.write(base_y.translate(ty))
        stream.write(base_u.translate(tu))
        stream.write(base_v.translate(tv))


def ensure_zero_rife_model(logs: Path) -> Path:
    """Create a deterministic zero-weight RIFE 4.25 model for acceptance.

    The runtime intentionally keeps production weights external. A complete
    zero model still exercises every graph dispatch and the texture bridge,
    while producing a predictable zero-flow, 50/50-mask blend and requiring
    no network access or licensed binary fixture in CI.
    """
    logs.mkdir(parents=True, exist_ok=True)
    path = logs / "rife425-zero.fgm"
    tensors: dict[str, tuple[int, tuple[int, int, int, int]]] = {}

    def conv(name: str, out: int, kh: int, kw: int, in_: int) -> None:
        tensors[f"{name}.weight"] = (0, (out, kh, kw, in_))
        tensors[f"{name}.bias"] = (1, (out, 1, 1, 1))

    conv("encode.cnn0", 16, 3, 3, 3)
    conv("encode.cnn1", 16, 3, 3, 16)
    conv("encode.cnn2", 16, 3, 3, 16)
    conv("encode.cnn3", 4, 4, 4, 16)
    for block, channels in enumerate((192, 128, 96, 64, 32)):
        prefix = f"block{block}"
        conv(f"{prefix}.conv0.0.conv", channels // 2, 3, 3,
             15 if block == 0 else 28)
        conv(f"{prefix}.conv0.1.conv", channels, 3, 3, channels // 2)
        for index in range(8):
            name = f"{prefix}.convblock.{index}"
            conv(f"{name}.conv", channels, 3, 3, channels)
            tensors[f"{name}.beta"] = (2, (channels, 1, 1, 1))
        conv(f"{prefix}.lastconv", 52, 4, 4, channels)

    header_fmt = "<8sIIIIIIII"
    entry_fmt = "<IIIIIIQQ"
    header_size = struct.calcsize(header_fmt)
    entry_size = struct.calcsize(entry_fmt)
    entries = sorted(tensors.items())
    names = bytearray()
    name_offsets: list[int] = []
    for name, _ in entries:
        name_offsets.append(len(names))
        names += name.encode("utf-8") + b"\0"

    table_off = header_size
    names_off = table_off + entry_size * len(entries)
    data_off = (names_off + len(names) + 15) // 16 * 16
    data_offsets: list[int] = []
    data_sizes: list[int] = []
    data_size = 0
    for _, (_, dims) in entries:
        data_size = (data_size + 15) // 16 * 16
        data_offsets.append(data_size)
        size = 4
        for dim in dims:
            size *= dim
        data_sizes.append(size)
        data_size += size
    expected_size = data_off + data_size

    if path.is_file() and path.stat().st_size == expected_size:
        with path.open("rb") as stream:
            if stream.read(8) == b"MPVFGNET":
                return path

    temp = path.with_suffix(".tmp")
    with temp.open("wb") as stream:
        stream.write(struct.pack(
            header_fmt, b"MPVFGNET", 1, 1, 0, len(entries), table_off,
            names_off, data_off, data_size,
        ))
        for ((_, (kind, dims)), name_off, offset, size) in zip(
                entries, name_offsets, data_offsets, data_sizes):
            stream.write(struct.pack(
                entry_fmt, name_off, kind, *dims, offset, size,
            ))
        stream.write(names)
        stream.write(b"\0" * (data_off - stream.tell()))
        # All tensor bytes are zero. Extending the file creates the same
        # logical data without allocating a second 22 MB Python byte string.
        stream.seek(expected_size - 1)
        stream.write(b"\0")
    os.replace(temp, path)
    return path


def encode_hwdec_sample(mpv: Path, out: Path, width: int, height: int,
                        fps: int, frames: int,
                        encoder_choices: tuple[tuple[str, str], ...] | None = None
                        ) -> tuple[Path | None, str]:
    if out.is_file() and out.stat().st_size > 0:
        return out, ""

    if encoder_choices is None:
        encoder_choices = (
            ("libx265", "preset=ultrafast,crf=28,g=30"),
            ("h264_mf", "g=30"),
        )
    last = ""
    for encoder, opts in encoder_choices:
        proc = subprocess.Popen(
            [
                str(mpv), "--no-config", "-",
                f"--ovc={encoder}", f"--ovcopts={opts}",
                "--of=mp4", "--no-audio", "--msg-level=all=error",
                f"--o={out}",
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        try:
            y4m_stream(proc.stdin, width, height, fps, frames)
            proc.stdin.close()
        except OSError:
            proc.stdin = None  # encoder died early; the wait below reports it
        try:
            _, err = proc.communicate(timeout=900)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate()
            last = f"{encoder} timed out"
            continue
        if proc.returncode == 0 and out.is_file() and out.stat().st_size > 0:
            return out, ""
        last = f"{encoder} failed: {(err or b'').decode(errors='replace')[-200:]}"
        if out.is_file():
            out.unlink()
    return None, last or "no usable video encoder in this mpv build"


def ensure_hwdec_sample(mpv: Path, logs: Path) -> tuple[Path | None, str]:
    """Encode a light, smooth, hardware-decodable fixture, using mpv itself.

    The generated y4m is raw video, so it is always software-decoded and can
    never exercise the zero-copy hwdec path. Cases that need that path - and
    need playback smooth enough to keep the ahead-of-time prepare populated,
    which the heavyweight gate samples do not provide - use this instead.

    Returns (path, reason). `path` is None when encoding is unavailable, in
    which case the caller should skip rather than fail: the encoder set is a
    build option, not something an acceptance run can assume.
    """
    # 640x360 at 120 fps for 10 s: decodes far inside a frame budget on any
    # D3D12 GPU, and the high rate relative to the display keeps a fresh source
    # frame arriving almost every vsync, which is what keeps entries pending in
    # the ahead-of-time prepare. Streamed through stdin rather than staged on
    # disk - the raw form is several hundred MB.
    return encode_hwdec_sample(
        mpv, logs / "hwdec-smooth.mp4", 640, 360, 120, 1200,
    )


def ensure_rife_hwdec_sample(mpv: Path,
                             logs: Path) -> tuple[Path | None, str]:
    """Encode a small 24 fps source for the native-GPU RIFE graph case."""
    # NVIDIA's D3D12 HEVC decoder rejects 160x96 even though software decode
    # accepts it. 320x192 remains inexpensive at div4 and is inside the native
    # decoder's supported extent on the gate GPU.
    return encode_hwdec_sample(
        mpv, logs / "hwdec-rife-320x192.mp4", 320, 192, 24, 144,
    )


def write_icc_gamma(path: Path, gamma: float,
                    display_lut: bool = False) -> None:
    """Generate a minimal ICC v2 display profile without external tools.

    sRGB colorants with a pure power transfer curve, so the ICC cases run
    identically on a runner with no calibrated display attached. The colorants
    are the D50-adapted ones the PCS requires; libplacebo measures them back
    slightly outside BT.709 and reports a BT.2020 containing gamut rather than
    an exact sRGB match. That is irrelevant here - only the transfer curve is
    asserted on - but do not use this fixture to test gamut handling.

    ``display_lut`` adds an MHC2 tag carrying a non-identity transfer LUT, i.e.
    the shape of the "sRGB to gamma 2.2" profiles that program the display
    pipeline itself.
    """
    def s15f16(value: float) -> bytes:
        return struct.pack(">i", round(value * 65536.0))

    def xyz_tag(x: float, y: float, z: float) -> bytes:
        return b"XYZ " + bytes(4) + s15f16(x) + s15f16(y) + s15f16(z)

    def curv_tag(value: float) -> bytes:
        # A count of one selects a single u8Fixed8 gamma value
        return b"curv" + bytes(4) + struct.pack(">IH", 1, round(value * 256.0))

    def text_tag(text: str) -> bytes:
        return b"text" + bytes(4) + text.encode("ascii") + b"\0"

    def desc_tag(text: str) -> bytes:
        ascii_bytes = text.encode("ascii") + b"\0"
        return (b"desc" + bytes(4) + struct.pack(">I", len(ascii_bytes)) +
                ascii_bytes + struct.pack(">IIHB", 0, 0, 0, 0) + bytes(67))

    def mhc2_tag(entries: int = 256) -> bytes:
        # Signature, reserved, entry count, min/peak CLL, then tag-relative
        # offsets to the identity matrix and the three transfer curves.
        matrix_off = 36
        curve_size = 8 + 4 * entries
        offsets = [matrix_off + 48 + i * curve_size for i in range(3)]
        head = (b"MHC2" + bytes(4) + struct.pack(">I", entries) +
                s15f16(0.005) + s15f16(80.0) +
                struct.pack(">IIII", matrix_off, *offsets))
        matrix = b"".join(s15f16(v) for v in
                          (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0))
        # x ** 1.1 deviates from the identity ramp by about as much as a real
        # sRGB -> 2.2 correction does, without claiming to be one: only the
        # presence of a non-identity curve is detected.
        curve = b"sf32" + bytes(4) + b"".join(
            s15f16((i / (entries - 1)) ** 1.1) for i in range(entries))
        return head + matrix + curve * 3

    # sRGB primaries and white point, chromatically adapted to the D50 PCS.
    tags = [
        (b"desc", desc_tag(f"mpv acceptance synthetic gamma {gamma:.1f}")),
        (b"wtpt", xyz_tag(0.96420, 1.00000, 0.82491)),
        (b"rXYZ", xyz_tag(0.43607, 0.22249, 0.01392)),
        (b"gXYZ", xyz_tag(0.38515, 0.71687, 0.09708)),
        (b"bXYZ", xyz_tag(0.14307, 0.06061, 0.71410)),
        (b"rTRC", curv_tag(gamma)),
        (b"gTRC", curv_tag(gamma)),
        (b"bTRC", curv_tag(gamma)),
        (b"cprt", text_tag("public domain")),
    ]
    if display_lut:
        tags.append((b"MHC2", mhc2_tag()))

    body = bytearray()
    entries = []
    data_start = 128 + 4 + 12 * len(tags)
    for signature, data in tags:
        body += bytes(-len(body) % 4)  # tag elements are 4-byte aligned
        entries.append((signature, data_start + len(body), len(data)))
        body += data

    table = struct.pack(">I", len(entries))
    for signature, offset, size in entries:
        table += signature + struct.pack(">II", offset, size)

    header = bytearray(128)
    struct.pack_into(">I", header, 0, data_start + len(body))
    struct.pack_into(">I", header, 8, 0x02100000)  # ICC 2.1
    header[12:16] = b"mntr"
    header[16:20] = b"RGB "
    header[20:24] = b"XYZ "
    struct.pack_into(">6H", header, 24, 2026, 1, 1, 0, 0, 0)
    header[36:40] = b"acsp"
    header[40:44] = b"MSFT"
    header[68:80] = s15f16(0.96420) + s15f16(1.00000) + s15f16(0.82491)
    path.write_bytes(bytes(header) + table + bytes(body))


def icc_sdr_gamma_cases(logs: Path) -> list[TestCase]:
    """SDR gamma handling on a display described by an ICC profile.

    A profile attached to the target takes over the output encode, which used
    to silently defeat --sdr-adjust-gamma: SDR sources were always converted
    from their tagged curve to the profile's one. They are now decoded with the
    profile's transfer instead, unless gamma adjustment was actually asked for.
    """
    profile = logs / "synthetic-gamma22.icc"
    write_icc_gamma(profile, 2.2)
    exotic = logs / "synthetic-gamma26.icc"
    write_icc_gamma(exotic, 2.6)
    # Tag the source explicitly: the WARP fixture is SDR while the hardware one
    # is HDR, and this case is about the source transfer, not about the sample.
    sdr_source = "--vf=format=colormatrix=bt.709:primaries=bt.709:transfer=bt.1886"
    hdr_source = "--vf=format=colormatrix=bt.2020-ncl:primaries=bt.2020:transfer=pq"
    # The profile describes an SDR display.  Force the corresponding DXGI
    # target so Windows HDR desktop auto-detection cannot replace it with a PQ
    # swapchain and (correctly, but vacuously for this test) disable the SDR
    # profile.  Keeping this local to the ICC cases leaves the HDR output cases
    # free to exercise the real desktop state.
    sdr_target = "--d3d12-output-csp=srgb"
    options = (f"--icc-profile={profile}", "--icc-cache=no",
               "--geometry=320x180", sdr_target)
    detected = r"Transfer function: Pure power gamma 2\.2"
    reinterpreted = r"Rendering SDR as-is on the profiled display"
    return [
        TestCase(
            name="icc-sdr-gamma-passthrough",
            options=(*options, sdr_source),
            required=(
                detected,
                reinterpreted + r": decoding ITU-R Rec\. BT\.1886"
                r"[^\r\n]* sources as Pure power gamma 2\.2",
            ),
        ),
        TestCase(
            name="icc-sdr-gamma-adjust",
            options=(*options, sdr_source, "--sdr-adjust-gamma=yes"),
            required=(detected,),
            forbidden=(reinterpreted,),
        ),
        TestCase(
            # An HDR source must keep its transfer so that it is still tone
            # mapped against the profile, whatever the SDR policy says.
            name="icc-hdr-source-untouched",
            options=(*options, hdr_source, "--hdr-compute-peak=yes"),
            required=(
                detected,
                r"reconfig to .*bt\.2020.*pq",
                r"pl_shader_color_map",
            ),
            forbidden=(reinterpreted,),
        ),
        TestCase(
            # Only the ambiguous SDR desktop curves are passed through. A
            # display deliberately calibrated to something else (here DCI's
            # 2.6) keeps the colorimetric conversion, which is the better
            # rendering for it.
            name="icc-exotic-gamma-untouched",
            options=(f"--icc-profile={exotic}", "--icc-cache=no",
                     "--geometry=320x180", sdr_target, sdr_source),
            required_any=((
                r"Transfer function: Pure power gamma 2\.6",
                r"Approximation gamma: 2\.6",
            ),),
            forbidden=(reinterpreted,),
        ),
    ]


# libplacebo's log line for an active HDR10 swapchain, and DXGI's refusal to
# present one. A machine whose driver rejects PQ presentation (or a display
# that cannot do it) reports the latter; the HDR cases then have nothing to
# assert and must not fail.
HDR_SWAPCHAIN = (r"D3D12 swapchain: format R10G10B10A2_UNORM, "
                 r"color space 12")
HDR_SWAPCHAIN_REFUSED = r"DXGI color space 12 is unavailable"
# The renderer encodes the output through the display profile with these.
ICC_OUTPUT_ENCODE = (r"generating ICC 3DLUT", r"pl_icc_encode")


HDR_SDR_DECODE = (r"Rendering SDR as-is on the HDR desktop: decoding "
                  r"([^\r\n]+?) sources as ([^\r\n]+)\.[ \t]*$")


def hdr_sdr_decode_check(expected: str | None) -> Callable[[str],
                                                           tuple[bool, list[str]]]:
    """Which curve SDR sources are decoded with on an HDR target.

    `expected` is the libplacebo name of the transfer function, or None when
    the tagged one has to be kept. A system whose driver refuses to present a
    PQ swapchain never reaches the policy, and the case then asserts nothing.
    """
    def check(combined: str) -> tuple[bool, list[str]]:
        if not re.search(HDR_SWAPCHAIN, combined):
            return True, []
        match = re.search(HDR_SDR_DECODE, combined, re.MULTILINE)
        if expected is None:
            if match:
                return False, [f"SDR source was reinterpreted as "
                               f"{match.group(2)!r} although the tagged "
                               f"transfer had to be kept"]
            return True, []
        if not match:
            return False, ["SDR source was not reinterpreted on the HDR target"]
        if match.group(2) != expected:
            return False, [f"SDR source decoded as {match.group(2)!r}, "
                           f"expected {expected!r}"]
        return True, []
    return check


def check_hdr_output_policy(combined: str) -> tuple[bool, list[str]]:
    """An HDR target must drop the display profile and decode SDR as 2.2.

    The profile describes how the panel responds to SDR values; an HDR target
    is encoded as PQ instead, so applying it would both pull the swapchain
    back to SDR (defeating HDR output entirely) and encode the frame through
    the wrong tone curve. SDR sources have no passthrough on such a target, so
    they are decoded per --sdr-in-hdr-transfer (2.2 by default) rather than
    from their tagged curve.
    """
    if not re.search(HDR_SWAPCHAIN, combined):
        return True, []  # no HDR swapchain on this system, nothing to assert
    failures = []
    if not re.search(r"Output state: HDR target, display profile dropped",
                     combined):
        failures.append("the display profile was not dropped for the HDR target")
    for pattern in ICC_OUTPUT_ENCODE:
        if re.search(pattern, combined):
            failures.append(f"HDR target still encodes through the profile "
                            f"({pattern})")
    ok, decode_failures = hdr_sdr_decode_check("Pure power gamma 2.2")(combined)
    failures += decode_failures
    return not failures, failures


def check_reference_white(combined: str) -> tuple[bool, list[str]]:
    """The system reference white must follow the display's color mode.

    Windows reports a real "SDR content brightness" level only in an advanced
    color mode; on an SDR desktop the API returns the fixed nominal 80 nits,
    which describes nothing and used to replace libplacebo's 203 nit reference
    white in the target color space (visible as a permanent, meaningless
    "Display: 0 / 80 cd/m²" in the stats overlay). Asserts whichever branch
    this runner's display is in.
    """
    match = re.search(r"Windows HDR auto-detect: [^\r\n]*?mode ([^,]+),"
                      r"[^\r\n]*?SDR white ([^,]+),", combined)
    if not match:
        return True, []  # composition mode, or no display detection at all
    mode, white = match.group(1), match.group(2)
    if mode == "SDR" and not white.startswith("n/a"):
        return False, [f"SDR desktop reported a system reference white "
                       f"({white}); it is a fixed placeholder there"]
    if mode != "SDR" and white.startswith("n/a"):
        return False, [f"{mode} desktop reported no system reference white"]
    return True, []


def hdr_output_cases(logs: Path) -> list[TestCase]:
    """Output policy on an HDR target (Windows in HDR mode).

    Forced through --d3d12-output-csp=pq so the policy is testable without an
    HDR display; the display profile is pinned to a synthetic one so the cases
    do not depend on what is installed on the runner.
    """
    profile = logs / "synthetic-gamma22.icc"
    write_icc_gamma(profile, 2.2)
    lut_profile = logs / "synthetic-gamma22-mhc2.icc"
    write_icc_gamma(lut_profile, 2.2, display_lut=True)
    sdr_source = "--vf=format=colormatrix=bt.709:primaries=bt.709:transfer=bt.1886"
    hdr_source = "--vf=format=colormatrix=bt.2020-ncl:primaries=bt.2020:transfer=pq"
    icc = (f"--icc-profile={profile}", "--icc-cache=no")
    lut_icc = (f"--icc-profile={lut_profile}", "--icc-cache=no")
    srgb_name = "IEC 61966-2-4 sRGB (CRT emulation)"
    pq_output = ("--d3d12-output-csp=pq", "--d3d12-output-format=rgb10_a2",
                 "--geometry=320x180")
    return [
        TestCase(
            name="hdr-target-profile-dropped",
            options=(*icc, *pq_output, sdr_source),
            post_check=check_hdr_output_policy,
        ),
        TestCase(
            # A display profile that programs the pipeline (MHC2) already
            # re-maps the desktop's SDR curve for everything on screen, and
            # assumes Windows' sRGB encode while doing so. Matching that encode
            # is what makes the correction land exactly once.
            name="hdr-target-display-lut-auto",
            options=(*lut_icc, *pq_output, sdr_source),
            required=(r"Display profile installs a hardware transfer LUT",),
            post_check=hdr_sdr_decode_check(srgb_name),
        ),
        TestCase(
            name="hdr-target-display-lut-override",
            options=(*lut_icc, *pq_output, sdr_source,
                     "--sdr-in-hdr-transfer=gamma2.2"),
            post_check=hdr_sdr_decode_check("Pure power gamma 2.2"),
        ),
        TestCase(
            name="hdr-target-sdr-transfer-srgb",
            options=(*icc, *pq_output, sdr_source,
                     "--sdr-in-hdr-transfer=srgb"),
            post_check=hdr_sdr_decode_check(srgb_name),
        ),
        TestCase(
            name="hdr-target-sdr-transfer-keep",
            options=(*icc, *pq_output, sdr_source,
                     "--sdr-in-hdr-transfer=keep"),
            post_check=hdr_sdr_decode_check(None),
        ),
        TestCase(
            name="hdr-target-sdr-gamma-adjust",
            options=(*icc, *pq_output, sdr_source, "--sdr-adjust-gamma=yes"),
            post_check=hdr_sdr_decode_check(None),
        ),
        TestCase(
            # An HDR source keeps its transfer on an HDR target, whatever the
            # SDR policy says: it is tone mapped, not reinterpreted.
            name="hdr-target-hdr-source-untouched",
            options=(*icc, *pq_output, hdr_source, "--hdr-compute-peak=yes"),
            required=(r"reconfig to .*bt\.2020.*pq",),
            post_check=hdr_sdr_decode_check(None),
        ),
        TestCase(
            name="display-reference-white",
            options=("--geometry=320x180",),
            required=(r"Windows HDR auto-detect:",),
            post_check=check_reference_white,
        ),
        TestCase(
            # The regression this whole policy exists for: a loaded display
            # profile used to replace the colorspace hint wholesale, so the
            # swapchain never left SDR and native HDR output silently never
            # happened. Either DXGI gets the PQ request, or it says it cannot
            # present it - never neither.
            name="hdr-hint-survives-icc-profile",
            options=(*icc, hdr_source, "--target-trc=pq",
                     "--geometry=320x180"),
            required_any=((HDR_SWAPCHAIN, HDR_SWAPCHAIN_REFUSED),),
        ),
    ]


def write_playlist(path: Path, samples: list[tuple[str, Path]]) -> None:
    entries = ["#EXTM3U"]
    entries.extend(media.as_posix() for _, media in samples)
    path.write_text("\n".join(entries) + "\n", encoding="utf-8")


def static_zero_copy_checks(repo: Path) -> dict[str, object]:
    mapper = repo / "video" / "out" / "d3d12" / "hwdec_d3d12va.c"
    result: dict[str, object] = {
        "path": str(mapper),
        "passed": False,
        "missing": [],
        "forbidden_hits": [],
    }
    if not mapper.is_file():
        result["missing"] = ["native D3D12VA mapper source"]
        return result

    source = mapper.read_text(encoding="utf-8")
    required = (
        "device_hwctx->device = p->d3d12->device",
        "d3d12va_refine_hwframes",
        "D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS",
        "pl_d3d12_wrap",
        "pl_d3d12_release_ex",
        "pl_d3d12_hold_ex",
        "frame->sync_ctx.fence",
        "D3D12_RESOURCE_STATE_COMMON",
        "AV_D3D12VA_FRAME_FLAG_TEXTURE_ARRAY",
        "Native D3D12VA is disabled on WARP",
    )
    forbidden = (
        "CopyTextureRegion",
        "WaitForSingleObject",
        "SetEventOnCompletion",
        "pl_tex_download",
        "av_hwframe_transfer_data",
    )
    result["missing"] = [item for item in required if item not in source]
    result["forbidden_hits"] = [item for item in forbidden if item in source]
    # The deinterlacer may allocate GPU output surfaces, but never downloads
    # decoded pixels or uses a copy as a replacement for native wrapping.
    for name in ("d3d12_deinterlace.c", "d3d12_vpp.c"):
        path = repo / "video" / "filter" / name
        if not path.is_file():
            result["missing"].append(f"GPU deinterlacer {name}")
            continue
        text = path.read_text(encoding="utf-8")
        for item in ("CopyTextureRegion", "pl_tex_download", "av_hwframe_transfer_data",
                     "mp_image_hw_download", "ID3D12Resource_Map",
                     "D3D12_VIDEO_PROCESS_DEINTERLACE_FLAG_BOB"):
            if item in text:
                result["forbidden_hits"].append(f"{name}: {item}")
    result["passed"] = not result["missing"] and not result["forbidden_hits"]
    return result


def tone_options(tone_map: str) -> tuple[str, ...]:
    return (
        "--vf=format=colormatrix=bt.2020-ncl:primaries=bt.2020:transfer=pq",
        "--target-prim=bt.709",
        "--target-trc=srgb",
        "--d3d12-output-format=rgba8",
        "--d3d12-output-csp=srgb",
        f"--tone-mapping={tone_map}",
        "--hdr-compute-peak=yes",
    )


# VRR and frame generation turn interpolation off for good. libplacebo also does this
# for as long as the frames come at the rate of the video, which happens whenever a slow
# machine skips refreshes ("fps ratio ... below threshold ..., disabling interpolation").
INTERPOLATION_OFF = r" active, disabling interpolation"

# Only emitted with anti-ringing enabled. The strength is a uniform, and the log
# shows generated names for those. test/test_acceptance_shader_markers.py checks
# this against the libplacebo source.
POLAR_ANTIRING_MARKER = r"mix\(lo, hi, psum / pw\)"


def feature_cases(extended: bool) -> list[TestCase]:
    cases = [
        TestCase(
            name="ewa-lanczos-scale-upscale-antiring",
            options=(
                "--geometry=1280x720",
                # The hardware fixture is an 8K source. Zoom into a smaller
                # source crop so this case really exercises the upscaler on
                # both the fixture and the generated WARP media.
                "--video-zoom=3",
                "--scale=ewa_lanczos",
                "--cscale=bilinear",
                "--dscale=bilinear",
                "--scale-antiring=0.8",
            ),
            required=(r"pl_shader_sample_polar", POLAR_ANTIRING_MARKER),
            scale_direction="up",
        ),
        TestCase(
            name="ewa-lanczos-cscale-chroma-antiring",
            options=(
                "--geometry=320x180",
                "--scale=bilinear",
                "--cscale=ewa_lanczos",
                "--dscale=bilinear",
                "--cscale-antiring=0.8",
            ),
            # At 1:1 luma size the 4:2:0 chroma planes are the only planes
            # which require an advanced upscaler, isolating cscale.
            required=(r"pl_shader_sample_polar", POLAR_ANTIRING_MARKER),
        ),
        TestCase(
            name="ewa-lanczos-dscale-downscale-antiring",
            options=(
                "--geometry=160x90",
                "--scale=bilinear",
                "--cscale=bilinear",
                "--dscale=ewa_lanczos",
                "--dscale-antiring=0.8",
            ),
            required=(r"pl_shader_sample_polar", POLAR_ANTIRING_MARKER),
            scale_direction="down",
        ),
    ]

    mixers = ["oversample", "linear", "mitchell"]
    if extended:
        mixers += ["catmull_rom", "gaussian", "bicubic"]
    for mixer in mixers:
        cases.append(TestCase(
            name=f"interpolation-{slug(mixer)}",
            options=(
                "--geometry=640x360",
                "--video-sync=display-resample",
                "--interpolation=yes",
                "--interpolation-threshold=-1",
                f"--tscale={mixer}",
                "--hwdec-extra-frames=16",
                # VRR is not this case's subject, and the renderer disables
                # interpolation while VRR presentation is active (by design).
                # The shipped d3d12-vrr=auto engages on any display that
                # states an adaptive-sync range, so without this pin the case
                # could not pass on VRR-capable hardware at all.
                "--d3d12-vrr=no",
            ),
            required=(r"pl_render_image_mix",),
            forbidden=(INTERPOLATION_OFF,),
            frames=24,
        ))

    cases.append(TestCase(
        name="display-fps-override-mismatch",
        options=(
            # 1:1 presentation (no scaler load): this case isolates the
            # vsync estimator, and with the shipped defaults (EWA-Lanczos +
            # 10-bit dither) WARP cannot sustain a 2x upscale at the display
            # rate - the estimator would then measure overload, not a wrong
            # clock. The display-sync feedback path (deadline re-anchoring,
            # interpolation mixing) is still fully exercised at 1:1.
            "--geometry=320x180",
            "--video-sync=display-resample",
            "--interpolation=yes",
            "--interpolation-threshold=-1",
            "--tscale=bicubic",
            # A deliberately wrong nominal (no monitor runs at 1000 Hz). With
            # a real, re-anchored vsync sample stream the measured clock must
            # still converge to the actual display rate and win over this
            # override; a synthetic or locked-in-wrong clock cannot.
            "--display-fps-override=1000",
            # Same reason as the interpolation cases: VRR is not the subject
            # here, and an active VRR presentation disables interpolation,
            # which this case forbids.
            "--d3d12-vrr=no",
        ),
        required=(r"pl_render_image_mix",),
        forbidden=(INTERPOLATION_OFF,),
        post_check=check_display_clock,
        frames=24,
    ))

    tone_maps = ["bt.2390"]
    if extended:
        tone_maps += [
            "auto", "clip", "mobius", "reinhard", "hable", "gamma",
            "linear", "spline", "bt.2446a", "st2094-40", "st2094-10",
        ]
    for tone_map in tone_maps:
        cases.append(TestCase(
            name=f"tone-map-{slug(tone_map)}-peak-detect",
            options=tone_options(tone_map),
            required=(
                r"reconfig to .*bt\.2020.*pq",
                r"pl_shader_detect_peak",
                r"pl_shader_color_map",
            ),
        ))

    cases += [
        TestCase(
            name="fp16-gradient-path-10bit-dither",
            options=(
                "--fbo-format=rgba16hf",
                "--dither=fruit",
                "--dither-depth=10",
                "--dither-size-fruit=8",
                "--temporal-dither=no",
                "--d3d12-output-format=rgb10_a2",
                "--d3d12-output-csp=srgb",
            ),
            required=(
                r"texture with format rgba16hf",
                r"Dithering to 10 bit depth",
                r"pl_shader_dither",
            ),
        ),
        TestCase(
            name="deband-grain",
            options=(
                "--deband=yes",
                "--deband-iterations=4",
                "--deband-threshold=48",
                "--deband-range=16",
                "--deband-grain=32",
            ),
            required=(r"pl_shader_deband",),
        ),
        TestCase(
            name="sigmoid-ewa-upscale",
            options=(
                "--geometry=1280x720",
                # Keep the high-resolution hardware fixture on a genuine
                # upscale path so sigmoidization and EWA are both emitted.
                "--video-zoom=3",
                "--fbo-format=rgba16hf",
                # Mark the test frame as SDR so libplacebo intentionally keeps
                # sigmoid scaling enabled; HDR sources disable sigmoidization
                # by design to avoid clipping out-of-range light values.
                "--vf=format=colormatrix=bt.709:primaries=bt.709:transfer=srgb",
                # Force the standard SDR reference white so this case
                # exercises the actual hooks even when Windows reports an
                # elevated HDR SDR white level for the active monitor.
                "--d3d12-output-format=rgba8",
                "--d3d12-output-csp=srgb",
                "--hdr-reference-white=203",
                "--scale=ewa_lanczos",
                "--sigmoid-upscaling=yes",
            ),
            required=(
                r"pl_shader_sigmoidize",
                r"pl_shader_unsigmoidize",
                r"pl_shader_sample_polar",
            ),
            scale_direction="up",
        ),
        TestCase(
            name="ordered-dither-10bit",
            options=(
                "--fbo-format=rgba16hf",
                "--dither=ordered",
                "--dither-depth=10",
                "--d3d12-output-format=rgb10_a2",
                "--d3d12-output-csp=srgb",
            ),
            required=(r"Dithering to 10 bit depth", r"pl_shader_dither"),
        ),
        TestCase(
            name="hdr10-output",
            options=(
                "--vf=format=colormatrix=bt.2020-ncl:"
                "primaries=bt.2020:transfer=pq",
                "--d3d12-output-format=rgb10_a2",
                "--d3d12-output-csp=pq",
            ),
            required_any=((
                r"D3D12 swapchain: format R10G10B10A2_UNORM, color space 12",
                r"falling back to SDR",
            ),),
        ),
        TestCase(
            # The early (pre-flip) HDR peak histogram is dispatched as a
            # standalone compute shader while PRE owns the source acquire.
            # The older dedicated PL_PREPARE_PEAK phase exposed two mistakes
            # that made it silently inert: the shader referenced the
            # descriptor by its requested name instead of the identifier
            # sh_desc() hands back (so it never compiled), and the prepare pass
            # did not acquire the source frame (so the plane texture was NULL
            # on the zero-copy hwdec path). Both failed quietly and fell back
            # to static HDR metadata, so assert the dispatch positively:
            # the marker comment only appears in the raw-plane kernel's GLSL,
            # and a histogram that never ran reads back all-zero and logs
            # "not yet ready, dropping".
            name="hdr-early-peak-detect",
            options=(
                "--vf=format=colormatrix=bt.2020-ncl:"
                "primaries=bt.2020:transfer=pq",
                "--hdr-peak-percentile=99.995",
                "--allow-delayed-peak-detect=no",
                "--tone-mapping=bt.2446a",
                "--target-trc=bt.1886",
                "--vd-queue-enable=yes",
            ),
            # "not yet ready, dropping" is a libplacebo TRACE message; it fires
            # for every histogram that reads back empty.
            msg_level=(
                "all=warn,vd=info,cplayer=info,vo/gpu-next=trace,vo/gpu=trace,"
                "vo/gpu-next/d3d12/libplacebo=trace,"
                "vo/gpu/d3d12/libplacebo=debug"
            ),
            required=(
                r"vec2\(textureSize\(_\w+, 0\)\)",
                r"// hdr_record_peak_next",
                r"tmp = textureLod\(_\w+, pos, 0\.0\)",
            ),
            forbidden=(
                r"Failed dispatching early peak detection",
                r"Failed creating early HDR peak detection shader",
                r"Peak detection buffer not yet ready, dropping",
                r"Failed reading peak detection buffer",
            ),
            frames=60,
            hardware_only=True,
        ),
        TestCase(
            name="scrgb-output",
            options=(
                "--vf=format=colormatrix=bt.2020-ncl:"
                "primaries=bt.2020:transfer=pq",
                "--target-trc=scrgb",
                "--d3d12-output-format=rgba16f",
                "--d3d12-output-csp=linear",
            ),
            required_any=((
                r"D3D12 swapchain: format R16G16B16A16_FLOAT, color space 1",
                r"falling back to SDR",
            ),),
        ),
        TestCase(
            name="output-format-auto-desktop-depth",
            options=(
                # Pin SDR so the auto path is the SDR 10-bit decision, not
                # the HDR/PQ hint (which selects RGB10A2 for other reasons).
                "--d3d12-output-csp=srgb",
            ),
            required=(r"Windows HDR auto-detect:",),
            post_check=check_auto_swapchain_format,
        ),
        TestCase(
            name="vo-gpu-smoke",
            vo="gpu",
            required=(r"VO: \[gpu\]",),
            frames=24,
        ),
    ]
    if extended:
        cases.append(TestCase(
            name="error-diffusion-dither",
            options=(
                "--geometry=320x180",
                "--fbo-format=rgba16hf",
                "--dither=error-diffusion",
                "--error-diffusion=sierra-lite",
                "--dither-depth=8",
                "--d3d12-output-format=rgba8",
                "--d3d12-output-csp=srgb",
            ),
            required=(r"pl_shader_error_diffusion",),
            forbidden=(r"Disabling error diffusion", r"falling back to fruit"),
        ))
    return cases


def smoke_case(label: str) -> TestCase:
    return TestCase(name=f"native-decode-{slug(label)}", frames=12)


def lifecycle_case(repo: Path, warp: bool) -> TestCase:
    script = repo / "TOOLS" / "lua" / "d3d12-lifecycle.lua"
    return TestCase(
        name="renderer-decoder-window-lifecycle",
        options=(
            "--loop-file=inf",
            f"--script={script}",
            "--d3d12-output-format=rgba8",
            "--d3d12-output-csp=srgb",
            # WARP can take seconds to scale one frame to fullscreen with EWA.
            *(("--scale=bilinear", "--dscale=bilinear", "--cscale=bilinear",
               "--deband=no") if warp else ()),
        ),
        required=(
            r"D3D12 lifecycle: pause ok",
            r"D3D12 lifecycle: resume ok",
            r"D3D12 lifecycle: exact seek/decoder flush ok",
            r"D3D12 lifecycle: resize shrink ok",
            r"D3D12 lifecycle: resize enlarge ok",
            r"D3D12 lifecycle: resize restore ok",
            r"D3D12 lifecycle: minimize window ok",
            r"D3D12 lifecycle: restore window ok",
            r"D3D12 lifecycle: enter fullscreen ok",
            r"D3D12 lifecycle: leave fullscreen ok",
            r"D3D12 lifecycle: swapchain/device recreation bgra8 ok",
            r"D3D12 lifecycle: swapchain/device recreation rgba8 ok",
            r"D3D12 lifecycle: completed",
        ),
        forbidden=(r"D3D12 lifecycle: FAIL",),
        frames=None,
    )


# Defaults of --hdr-peak-rise-rate / --hdr-peak-fall-rate, in 1% PQ per
# second, plus the quantization step of the reported values (1/1024 PQ) and a
# little slack for the sampling clock.
HDR_PEAK_RISE_RATE = 25.0e-2
HDR_PEAK_FALL_RATE = 10.0e-2
HDR_PEAK_SAMPLE_SLACK = 3.0 / 1024.0


def check_hdr_peak_stability(combined: str) -> tuple[bool, list[str]]:
    """Every reset must re-prime the peak, and nothing else may move it fast.

    Three failure modes are covered. If the peak state is no longer primed
    synchronously after a reset, the frames right after a seek are tone mapped
    from static metadata and the image jumps once the histogram lands - the
    behavior this case exists to prevent. If the scene cut detector loses its
    spatial confirmation, it fires on ordinary brightness changes inside a shot
    instead of on cuts, which is what makes tone mapping pulsate; the fixture
    clip has a handful of real cuts, so a flood of them means the gate broke.
    And between those two, the sampled peak - the value the tone curve is
    actually built from - may only ever move at the configured rate limit.
    """
    # `combined` holds the log file plus the terminal output, which repeats
    # most lines. Anchor on the log file's timestamp prefix so nothing is
    # counted twice.
    stamped = r"^\[\s*[\d.]+\]\[\w\]\[[^\]]+\] "
    seeks = len(re.findall(stamped + r"D3D12 hdr-peak: seek \d+ to",
                           combined, re.MULTILINE))
    primes = len(re.findall(stamped + r"Peak detection primed",
                            combined, re.MULTILINE))
    cuts = len(re.findall(stamped + r"Peak detection scene cut",
                          combined, re.MULTILINE))
    samples = [
        (float(t), float(avg), float(mx))
        for t, avg, mx in re.findall(
            stamped + r"D3D12 hdr-peak: sample t=([\d.]+) avg=([\d.]+) "
            r"max=([\d.]+)",
            combined, re.MULTILINE,
        )
    ]
    errors = []
    if seeks < 1:
        errors.append("the script performed no seek")
    if primes < seeks + 1:
        errors.append(
            f"peak primed {primes} time(s) for {seeks} seek(s) plus playback "
            f"start: a reset left the tone map without a measured peak",
        )
    if cuts > 4 * (seeks + 1):
        errors.append(
            f"{cuts} scene cuts detected across {seeks + 1} playback "
            f"segments: the spatial confirmation is not rejecting brightness "
            f"changes inside a shot",
        )
    if len(samples) < 10:
        errors.append(f"only {len(samples)} peak samples recorded")

    # A prime and a scene cut are the two places where the peak is allowed to
    # jump; everything else has to obey the rate limit. Sampling is coarser
    # than the measurement rate, so a jump can only be attributed to the
    # segment it falls into, not to an individual log line - hence the budget.
    jump_budget = primes + cuts
    violations = []
    for (t0, avg0, max0), (t1, avg1, max1) in zip(samples, samples[1:]):
        span = max(t1 - t0, 0.0)
        # One event moves both values at once, so a sample interval counts as
        # a single jump no matter which of them exceeded the limit.
        hits = []
        for label, before, after in (("avg", avg0, avg1), ("max", max0, max1)):
            rate = HDR_PEAK_RISE_RATE if after > before else HDR_PEAK_FALL_RATE
            allowed = rate * span + HDR_PEAK_SAMPLE_SLACK
            if abs(after - before) > allowed:
                hits.append(
                    f"{label} {before:.5f} -> {after:.5f} in {span * 1e3:.0f} "
                    f"ms (limit {allowed:.5f})",
                )
        if hits:
            violations.append(", ".join(hits))
    if len(violations) > jump_budget:
        errors.append(
            f"detected peak moved faster than the rate limit "
            f"{len(violations)} time(s), more than the {jump_budget} "
            f"prime/scene-cut event(s) that may jump: "
            f"{'; '.join(violations[:5])}",
        )
    return not errors, errors


def hdr_peak_stability_case(repo: Path) -> TestCase:
    script = repo / "TOOLS" / "lua" / "d3d12-hdr-peak.lua"
    return TestCase(
        name="hdr-peak-reset-stability",
        options=(
            # Force PQ so the case does not depend on the fixture carrying HDR
            # metadata of its own.
            "--vf=format=colormatrix=bt.2020-ncl:"
            "primaries=bt.2020:transfer=pq",
            "--target-trc=bt.1886",
            "--hdr-peak-percentile=99.995",
            "--allow-delayed-peak-detect=no",
            f"--script={script}",
        ),
        forbidden=(
            r"D3D12 hdr-peak: FAIL",
            r"Failed reading peak detection buffer",
        ),
        required=(r"D3D12 hdr-peak: completed",),
        post_check=check_hdr_peak_stability,
        frames=None,
        hardware_only=True,
    )


# Audio must start within this much of the seek target. The failure this
# guards against starts a whole GOP early (1.8 s on the 120 fps fixture), and
# a correct trim lands within one video frame plus the AO's reported position
# lag, so anything in between separates the two cleanly.
POST_SEEK_AVSYNC_TOLERANCE = 0.25
# Below this, the demuxer landed close enough to the target that a missing
# trim would not have been visible - such a seek proves nothing.
POST_SEEK_MIN_GOP = 0.30


def check_post_seek_avsync(combined: str) -> tuple[bool, list[str]]:
    """After an exact seek, audio must start at the target, not at the keyframe.

    The demuxer seeks to the keyframe before the target, so its first audio
    packets can be a whole GOP early. mpv trims them to the video position; if
    that trim is skipped, audio plays ahead of video by the GOP distance and
    display sync repeats every frame up to 10x to let it catch up, which is
    seconds of slow motion after every seek that lands mid-GOP.

    Both halves are checked: the audio position right after the restart (the
    defect itself, a position and therefore independent of machine speed) and
    the A/V difference over the following second (its visible consequence).
    The case also proves it exercised the condition at all - a fixture whose
    keyframes sit on the seek targets would pass vacuously.
    """
    stamped = r"^\[\s*[\d.]+\]\[\w\]\[[^\]]+\] "
    gops = {
        int(index): float(gop)
        for index, gop in re.findall(
            stamped + r"D3D12 post-seek-avsync: landed seek=(\d+) "
            r"target=[\d.-]+ keyframe=[\d.-]+ gop=([\d.-]+)",
            combined, re.MULTILINE,
        )
    }
    samples: dict[int, list[tuple[float, float, float]]] = {}
    for index, target, apts, avsync in re.findall(
        stamped + r"D3D12 post-seek-avsync: sample seek=(\d+) "
        r"target=([\d.-]+) apts=([\d.-]+) tpos=[\d.-]+ avsync=([\d.-]+)",
        combined, re.MULTILINE,
    ):
        samples.setdefault(int(index), []).append(
            (float(target), float(apts), float(avsync)))

    errors = []
    if not samples:
        return False, ["the script recorded no A/V samples"]

    for index in sorted(samples):
        target, apts, _ = samples[index][0]
        offset = apts - target
        if abs(offset) > POST_SEEK_AVSYNC_TOLERANCE:
            errors.append(
                f"seek {index} to {target:.3f} s started audio at "
                f"{apts:.3f} s ({offset:+.3f} s off the target, limit "
                f"{POST_SEEK_AVSYNC_TOLERANCE:.2f} s): the audio was not "
                f"trimmed to the seek target",
            )
        worst = max(samples[index], key=lambda s: abs(s[2]))
        if abs(worst[2]) > POST_SEEK_AVSYNC_TOLERANCE:
            errors.append(
                f"seek {index} to {target:.3f} s reached an A/V difference of "
                f"{worst[2]:+.3f} s (limit "
                f"{POST_SEEK_AVSYNC_TOLERANCE:.2f} s): display sync has to "
                f"drop or repeat frames to recover from it",
            )

    exercised = [index for index, gop in gops.items()
                 if gop >= POST_SEEK_MIN_GOP and index in samples]
    if not exercised:
        measured = ", ".join(f"seek {index}: {gops[index]:.3f} s"
                             for index in sorted(gops)) or "none measured"
        errors.append(
            f"no seek target landed at least {POST_SEEK_MIN_GOP:.2f} s after "
            f"its keyframe ({measured}); this fixture cannot show the defect, "
            f"use a source with longer GOPs",
        )
    return not errors, errors


def check_frame_gen_active(combined: str) -> tuple[bool, list[str]]:
    """Fail unless frame generation actually synthesized frames.

    Silent passthrough is the dangerous failure mode: if the per-vsync
    timestep is wrong every phase is 0, every vsync presents a real frame, and
    playback looks completely normal. Only the count distinguishes the two.
    """
    errors: list[str] = []
    counts = [
        int(m.group(1))
        for m in re.finditer(
            r"frame generation: (\d+) frames in [\d.]+ s", combined
        )
    ]
    if not counts:
        errors.append(
            "no 'frame generation:' report - frame generation never ran"
        )
    elif max(counts) == 0:
        errors.append(
            "frame generation reported 0 synthesized frames "
            "(silent passthrough: every vsync presented a real frame)"
        )
    return not errors, errors


def frame_gen_cases(rife_model: Path) -> list[TestCase]:
    """Frame generation: synthesis runs, the ratio cap scales it, and the
    ahead-of-time prepare survives having two pre-stage composites alive."""
    base = (
        "--frame-gen=blend",
        "--video-sync=display-resample",
        "--geometry=320x180",
    )
    verbose = "all=info,cplayer=v,vd=v,vo/gpu-next=v"
    return [
        TestCase(
            name="frame-gen-blend",
            # The governor turns it off if the GPU is too slow, which WARP can be
            # at any time. It has its own unit test. Looping, because there is
            # nothing to generate while WARP can't even draw all source frames.
            options=(*base, "--frame-gen-governor=no", "--loop-file=inf"),
            msg_level=verbose,
            post_check=check_frame_gen_active,
            forbidden=(
                r"Frame generation shader unavailable",
                r"Frame synthesis unavailable",
            ),
            frames=24,
        ),
        TestCase(
            # Frame generation owns the temporal path; running the mixer on
            # top would blend synthesized frames back together, which is the
            # artifact it exists to remove.
            name="frame-gen-disables-interpolation",
            options=(*base, "--interpolation=yes", "--tscale=oversample"),
            msg_level=verbose,
            required=(r"Frame generation active, disabling interpolation",),
            frames=60,
        ),
        TestCase(
            # Requesting the learned synthesizer without weights must be an
            # explicit, safe real-frame fallback, never a silent blend.
            name="frame-gen-rife-missing-model",
            options=(
                "--frame-gen=rife",
                "--frame-gen-model=",
                "--video-sync=display-resample",
                "--geometry=320x180",
            ),
            msg_level=verbose,
            required=(
                r"--frame-gen=rife requires --frame-gen-model=.*presenting real frames",
            ),
            forbidden=(r"frame generation: texture runtime",),
            frames=12,
        ),
        TestCase(
            # Complete learned path on a native D3D12 GPU. The dedicated
            # 320x192/24 fps hwdec fixture keeps both decoding and the full RIFE
            # graph deterministic and bounded; WARP would make this a CPU
            # throughput test rather than renderer acceptance.
            name="frame-gen-rife",
            options=(
                "--frame-gen=rife",
                f"--frame-gen-model={rife_model}",
                "--frame-gen-governor=no",
                "--frame-gen-flow-div=4",
                "--frame-gen-max-ratio=2",
                "--display-fps-override=120",
                "--video-sync=display-resample",
                "--geometry=320x192",
            ),
            msg_level=verbose,
            required=(
                r"frame generation: loaded .* \(158 tensors,",
                r"frame generation: texture runtime 320x192, inference 128x64",
            ),
            forbidden=(
                r"RIFE dispatch failed",
                r"PRE composite is not normalized RGB",
                r"failed creating the texture runtime",
            ),
            post_check=check_frame_gen_active,
            frames=72,
            hardware_only=True,
        ),
        TestCase(
            # A cap of 1 leaves nothing to synthesize at any sane refresh
            # ratio, so the whole path must fall back to real frames without
            # erroring - the fallback is what keeps synthesis unable to break
            # correctness.
            name="frame-gen-ratio-cap-off",
            options=(*base, "--frame-gen-max-ratio=1"),
            msg_level=verbose,
            forbidden=(
                r"Frame generation shader unavailable",
                r"\[.*\] Error",
            ),
            frames=60,
        ),
        TestCase(
            # Regression: the pre-stage composite pool made
            # `pl_render_image_prepare`'s reuse check reachable for frames
            # whose zero-copy plane textures do not exist yet, and it
            # dereferenced them. The ahead-of-time prepare only runs on the
            # native hwdec path, so this cannot be covered under WARP.
            #
            # Covers frame generation running on the native zero-copy path
            # alongside the ahead-of-time prepare, and that it survives a long
            # run.
            #
            # Runs on its own light fixture (see HWDEC_SMOOTH_CASES /
            # ensure_hwdec_sample) rather than the supplied sample: the gate
            # samples are heavy enough that frames get dropped and the prepare
            # pipeline never stays populated, so the case would not exercise
            # what it is named after.
            #
            # RESIDUAL GAP: the unmapped-plane state itself is not asserted.
            # It is genuinely rare - the renderer's "planes not mapped" trace
            # fires twice in 12 s on 4K120 content and zero times on anything
            # the harness can generate - so a `required` pattern would be
            # flaky, which is worse than an honest gap. The guard is verified
            # by the crash repro and by reasoning, not by this case.
            name="frame-gen-prepare-zero-copy",
            options=(*base, "--length=25"),
            msg_level=verbose,
            post_check=check_frame_gen_active,
            frames=None,
            hardware_only=True,
        ),
    ]


# mpv writes --log-file lines as "[<seconds>][<level>][<module>] <text>"
# (common/msg.c: "[%8.3f][%c][%s] "), always timestamped, while the console
# copy of the same events carries no such prefix. run_case() concatenates
# log file and console output, so every event appears twice in `combined`;
# scanning only log-file-formatted lines sees each event exactly once, in
# order. Captures without any log-file lines (console-only) are not
# duplicated and fall back to all lines.
_LOG_FILE_LINE = re.compile(r"^\[\s*\d+\.\d{3}\]\[.\]\[")


def _vrr_scan_lines(combined: str) -> list[str]:
    """The lines VRR event scanning should see, in order.

    Prefers log-file-formatted lines (each event exactly once); falls back
    to all lines when the capture has none (console-only capture, which is
    not duplicated).
    """
    lines = [m.group(0)
             for m in re.finditer(r"^[^\r\n]+", combined, re.MULTILINE)]
    stamped = [line for line in lines if _LOG_FILE_LINE.match(line)]
    return stamped if stamped else lines


def _vrr_event_kind(body: str) -> str | None:
    """Classify a "D3D12 VRR:" line body; None for non-outcome lines."""
    if body.startswith("auto not engaging"):
        return "refused"
    if body.startswith("engaged, declaring"):
        return "engaged"
    if body.startswith(("display locked at", "display follows the presents")):
        return "locked"
    if (body.startswith("display did not follow") or
            body.startswith("disengaged (display did not follow")):
        return "reverted"
    return None


def _vrr_is_boundary(body: str) -> bool:
    """Lines that end the current engagement interval for pacing purposes:
    a new engage, any disengage, or a retarget. A confirmation lock does not
    end the engagement - pacing continues after it."""
    return body.startswith((
        "engaged, declaring", "disengaged (", "retargeting to",
    ))


def _vrr_pacing_converged(segment: str) -> bool:
    """Any sync line in the segment shows the estimated rate converged onto
    the declared nominal (2%) with jitter <= 0.05 - i.e. presents are paced
    to the declared grid."""
    pattern = re.compile(
        r"D3D12 sync: nominal ([0-9.]+) Hz, estimated ([0-9.]+) Hz, "
        r"jitter ([0-9.]+),.* VRR on", re.IGNORECASE)
    for match in pattern.finditer(segment):
        nominal, estimated, jitter = map(float, match.group(1, 2, 3))
        if (nominal > 0 and
                abs(estimated - nominal) <= 0.02 * nominal and
                jitter <= 0.05):
            return True
    return False


def check_vrr_presents_paced(combined: str) -> tuple[bool, list[str]]:
    """While VRR is engaged, presents must be paced to the declared grid.

    A sync-interval-0 present never blocks, so without the declared-grid
    pacer the render loop free-runs: the panel stays at its maximum refresh
    rate, every declared slot collapses into a burst, and the core's vsync
    stream (the pacer slot times) becomes a burst-anchored garbage mix - the
    estimated rate lands far off the declared nominal with heavy jitter.
    With pacing, the estimated rate converges onto the declared rate with
    near-zero jitter, which is exactly what the per-second overlay line
    reports.

    The check is scoped per engagement interval (engage -> next state-change
    line): a converged line from an earlier engagement cannot mask a later
    un-paced one. Every interval that produced VRR-on sync lines must contain
    a converged one. Residual limitation: the overlay's sync lines carry no
    monitor token, so correlation is per engagement interval, not per monitor
    token; a single window presents on one monitor at a time, so intervals
    cannot overlap.
    """
    lines = _vrr_scan_lines(combined)
    bodies = [re.search(r"D3D12 VRR: ([^\r\n]*)", text) for text in lines]
    intervals = []  # (start_idx, end_idx) per engagement
    for idx, m in enumerate(bodies):
        if m and m.group(1).startswith("engaged, declaring"):
            end = len(lines)
            for j in range(idx + 1, len(lines)):
                bj = bodies[j]
                if bj and _vrr_is_boundary(bj.group(1)):
                    end = j
                    break
            intervals.append((idx, end))
    judged = 0
    for start, end in intervals:
        segment = "\n".join(lines[start:end])
        if "VRR on" not in segment:
            continue  # too short to judge (no overlay line landed inside)
        judged += 1
        if not _vrr_pacing_converged(segment):
            return False, [
                "an engagement interval produced VRR-on sync lines but none "
                "converged to the declared rate (2%) with jitter <= 0.05: "
                "presents are not paced to the declared grid",
            ]
    if judged == 0:
        return False, [
            "no engagement interval produced any VRR-on sync line to judge "
            "pacing from",
        ]
    return True, []


def check_vrr_auto_transition(combined: str) -> tuple[bool, list[str]]:
    """Auto must leave a valid clock on every monitor it touches.

    A display that states no adaptive-sync range never enters the managed
    path at all (see mp_d3d12_vrr_target), so the refusal line is the
    expected outcome there - and the only requirement left is that managed
    VRR really stayed off on that monitor. The stated-range rule itself is
    covered deterministically by test/d3d12_vrr.c.

    Outcomes are correlated per monitor through the "monitor N" token the
    state machine logs: a refusal on one monitor must not fail an engagement
    on another, and two same-rate monitors must not share an outcome. An
    engagement that ends in a confirmation revert is a failure, not an
    accepted outcome: auto only engages where the EDID states an
    adaptive-sync range, so a panel that stated one and then did not follow
    the declared rate has a real problem (driver profile, cable, WARP) that
    this case must surface instead of green-lighting.

    Event scanning sees each log event exactly once: only log-file-formatted
    lines are scanned when present (run_case() concatenates the log file with
    the console copy of the same events), so a duplicated or truncated
    console tail cannot invent a missing outcome. Pacing is judged per
    engagement interval after each confirmation lock (see
    check_vrr_presents_paced for the residual per-interval limitation).
    """
    lines = _vrr_scan_lines(combined)
    events: dict[int, list[tuple[int, str]]] = {}
    for idx, text in enumerate(lines):
        m = re.search(r"D3D12 VRR: ([^\r\n]*)", text)
        if not m:
            continue
        kind = _vrr_event_kind(m.group(1))
        if kind is None:
            continue
        token = re.search(r"monitor (\d+)", m.group(1))
        monitor = int(token.group(1)) if token else 0
        events.setdefault(monitor, []).append((idx, kind))

    if not events:
        return False, ["no auto outcome lines (refusal, engagement, "
                       "confirmation or revert) at all"]

    bodies = [re.search(r"D3D12 VRR: ([^\r\n]*)", text) for text in lines]

    def segment_after(idx: int) -> str:
        """Log text from line idx to the next engagement boundary."""
        end = len(lines)
        for j in range(idx + 1, len(lines)):
            bj = bodies[j]
            if bj and _vrr_is_boundary(bj.group(1)):
                end = j
                break
        return "".join(lines[idx:end])

    failures = []
    for monitor, timeline in sorted(events.items()):
        kinds = [kind for _, kind in timeline]
        if "engaged" not in kinds:
            continue  # refusals only: the expected outcome on that monitor
        where = f"monitor {monitor}" if monitor else "an unidentified monitor"
        if "refused" in kinds:
            failures.append(f"auto both refused and engaged on {where}")
            continue
        last_engage = max(idx for idx, kind in timeline if kind == "engaged")
        after = [(idx, kind) for idx, kind in timeline if idx > last_engage]
        after_kinds = [kind for _, kind in after]
        if "locked" in after_kinds:
            # Every confirmation lock on this monitor must be followed by
            # converged pacing before the engagement ends.
            for idx, kind in after:
                if kind != "locked":
                    continue
                if not _vrr_pacing_converged(segment_after(idx)):
                    failures.append(
                        f"auto confirmed on {where} but no converged VRR-on "
                        f"pacing line followed the lock before the engagement "
                        f"ended: presents are not paced to the declared grid",
                    )
        elif "reverted" in after_kinds:
            failures.append(
                f"auto engaged on {where} but the display did not follow "
                f"the declared rate (confirmation revert); the EDID states "
                f"an adaptive-sync range there, so this is a real failure, "
                f"not an accepted outcome",
            )
        else:
            failures.append(
                f"auto engaged on {where} with no confirmation outcome "
                f"(neither locked nor reverted)",
            )

    return not failures, failures


def check_vrr_pause_suspend(combined: str) -> tuple[bool, list[str]]:
    """Pausing must take the panel off the declared grid, resuming must put it
    back.

    The state machine suspends on pause, but that decision lives in the
    per-present path, so pausing also has to force one last present; without
    it the suspension never reaches the display and this ordering does not
    appear.
    """
    events = re.findall(
        r"D3D12 VRR: (engaged, declaring|disengaged \(playback paused\))",
        combined)
    engaged = [i for i, e in enumerate(events) if e.startswith("engaged")]
    paused = [i for i, e in enumerate(events) if e.startswith("disengaged")]
    if len(engaged) >= 2 and paused and engaged[0] < paused[0] < engaged[-1]:
        return True, []
    return False, [
        "expected engage -> disengage (playback paused) -> engage, got: " +
        (", ".join(events) or "no VRR state transitions at all"),
    ]


PAUSED_REFRESH_LINE = re.compile(
    r"Paused refresh: (running|stopped) after ([0-9]+) presents in ([0-9.]+) s "
    r"\(([0-9.]+) Hz, display ([0-9.]+) Hz\)")


def check_paused_refresh_state(combined: str) -> tuple[bool, list[str]]:
    """Paused refresh starts on pause, goes on by itself, and stops on resume.

    How long that takes does not matter here, test/paused_refresh.c covers the
    pacing. The one rate that a slow machine can not cause is one that is too high:
    the display takes one present for each refresh, and the rest has to fit into the
    queue. More than that means that the presents do not wait for the display.
    """
    lines = _vrr_scan_lines(combined)
    order = []
    for line in lines:
        match = PAUSED_REFRESH_LINE.search(line)
        if match:
            order.append(match.group(1))
            presents, seconds, _, display = map(float, match.groups()[1:])
            limit = display * seconds * 1.02 + 10
            if display > 0 and presents > limit:
                return False, [
                    f"{presents:.0f} presents in {seconds:.3f} s on a "
                    f"{display:.3f} Hz display: not paced by the display"]
        elif "Paused refresh: re-presenting the current frame" in line:
            order.append("started")
    if order[:3] != ["started", "running", "stopped"]:
        return False, ["expected paused refresh to start, run and stop, got: " +
                       (", ".join(order) or "nothing")]
    return True, []


def check_pause_refresh_cadence(combined: str) -> tuple[bool, list[str]]:
    """A paused window must keep presenting at the display's refresh rate.

    A variable-refresh panel refreshes when a frame arrives (also at sync
    interval 1), so a paused player that stops presenting leaves it at its
    VRR floor. Far below the display rate means the re-presents are not keeping up
    (the panel would sag toward its floor), far above means they are not paced by
    the display at all. The initial queue fill (up to --swapchain-depth presents
    back to back) is inside the upper tolerance.
    """
    seen = []
    for match in PAUSED_REFRESH_LINE.finditer(combined):
        if match.group(1) != "stopped":
            continue
        presents, rate, display = int(match.group(2)), float(match.group(4)), \
            float(match.group(5))
        seen.append(f"{presents} presents at {rate:.3f} Hz "
                    f"(display {display:.3f} Hz)")
        if presents >= 2 and display > 0 and \
                0.9 * display <= rate <= 1.1 * display:
            return True, []
    return False, [
        "expected a paused-refresh cadence within 90-110% of the display "
        "rate, got: " + ("; ".join(seen) or "no paused-refresh stop line"),
    ]


def pause_refresh_cases(repo: Path) -> list[TestCase]:
    """Paused refresh keeps a paused window presenting on every refresh, so a
    VRR panel does not drop to its floor. This covers the states and the option.
    test/paused_refresh.c has the pacing, display_timing_cases() measures it."""
    script = repo / "TOOLS" / "lua" / "d3d12-pause-refresh.lua"
    msg_level = "all=info,vo/gpu-next=v,vo/gpu-next/d3d12=v"
    return [
        TestCase(
            # yes, so neither focus nor the display's EDID decides.
            name="d3d12-pause-refresh-state",
            options=(
                "--d3d12-vrr-pause-refresh=yes",
                f"--script={script}",
                "--loop-file=inf",
                "--geometry=320x180",
                # Managed VRR declares its own rate, but the limit is that of the
                # display.
                "--d3d12-vrr=no",
            ),
            msg_level=msg_level,
            frames=None,
            required=(
                r"D3D12 pause refresh: done",
                r"D3D12 paused refresh: re-presenting every refresh while "
                r"paused \(mode=yes",
            ),
            forbidden=(r"D3D12 pause refresh: FAIL",),
            post_check=check_paused_refresh_state,
        ),
        TestCase(
            # no restores present-on-redraw-only pausing.
            name="d3d12-pause-refresh-off",
            options=(
                "--d3d12-vrr-pause-refresh=no",
                f"--script={script}",
                "--script-opts-append=d3d12-pause-refresh-expect=no",
                "--loop-file=inf",
                "--geometry=320x180",
            ),
            msg_level=msg_level,
            frames=None,
            required=(
                r"D3D12 pause refresh: done",
                r"D3D12 paused refresh: off \(mode=no",
            ),
            forbidden=(
                r"Paused refresh: re-presenting",
                r"D3D12 pause refresh: FAIL",
            ),
        ),
    ]


def range_conversion_cases(repo: Path, logs: Path) -> list[TestCase]:
    """Cycle native levels and the original user hooks through actual input.

    The native case uses the shipped input.conf, where Shift+L is bound. A user
    binding must work instead of that as well; the hardware case also requires
    the texture-returning MAINPRESUB hook to reach the split PRE path.
    """
    script = repo / "TOOLS" / "lua" / "d3d12-range-conversion.lua"
    compress = logs / "range-compress.hook"
    expand = logs / "range-expand.hook"
    prefix = "//!HOOK MAINPRESUB\n//!BIND HOOKED\n"
    compress.write_text(prefix + "vec4 hook() { return HOOKED_texOff(0) * "
                        "(219.0 / 255.0) + (16.0 / 255.0); }\n", encoding="utf-8")
    expand.write_text(prefix + "vec4 hook() { return (HOOKED_texOff(0) - "
                      "(16.0 / 255.0)) * (255.0 / 219.0); }\n", encoding="utf-8")
    binding = logs / "range-input.conf"
    binding.write_text(
        f'L cycle-values glsl-shaders "" "{compress.as_posix()}" '
        f'"{expand.as_posix()}" "{expand.as_posix()};{expand.as_posix()}"\n',
        encoding="utf-8",
    )
    options = (f"--script={script}", "--geometry=320x180", "--swapchain-depth=2",
               "--input-default-bindings=yes")
    forbidden = (r"D3D12 range conversion: FAIL", r"Failed executing hook",
                 r"Failed pre-rendering frame cache entry", r"Failed rendering frame")
    return [
        TestCase(
            name="range-conversion-native",
            options=(*options, f"--input-conf={repo / 'etc' / 'input-d3d12.conf'}"),
            frames=None,
            required=(r"D3D12 range conversion: done \(native\)",),
            forbidden=forbidden,
        ),
        TestCase(
            name="range-conversion-hooks",
            options=(*options, f"--input-conf={binding}",
                     "--script-opts-append=d3d12-range-conversion-custom=yes"),
            hardware_only=True, frames=None,
            msg_level="all=info,vo/gpu-next=debug",
            required=(r"D3D12 range conversion: done \(custom\)",
                      r"Preparing RGB hook texture for cached PRE dispatch"),
            forbidden=forbidden,
        ),
    ]


D3D11VA_POOL_ALLOC = re.compile(
    r"Allocated a fixed pool of (\d+) hw surfaces "
    r"\((\d+) for the codec including (\d+) active frame threads, "
    r"(\d+) extra for the player, queue and temporal filters; "
    r"VO frame refs (-?\d+), player hints (\d+), temporal reserve (\d+)\)")
D3D11VA_POOL_ERROR = re.compile(
    r"Fixed D3D11VA pool needs (\d+) surfaces "
    r"\((\d+) for the codec, (\d+) extra for the player and temporal filters, "
    r"including (\d+) temporal\), exceeding the driver limit of (\d+)\. "
    r"Each active frame thread consumes one surface \(currently (\d+)\)\.")


def check_d3d11va_pool(combined: str, expected_codec: int = 21,
                       expected_threads: int = 4,
                       allow_rejection: bool = False,
                       expected_codec_base: int = 17) -> tuple[bool, list[str]]:
    """Validate real D3D11VA pool logs and derive the active-thread boundary.

    Exactly one allocation is required when rejection is not allowed, which
    also proves that filter insertion/removal did not reallocate the pool.
    A heavy-budget case may instead accept one arithmetically consistent
    fail-loud rejection; its INFO line still exposes the availability impact.
    """
    allocations = list(D3D11VA_POOL_ALLOC.finditer(combined))
    rejections = list(D3D11VA_POOL_ERROR.finditer(combined))
    failures = []
    if len(allocations) > 1:
        failures.append(f"pool was allocated {len(allocations)} times; "
                        "filter toggling reallocated it")
    if len(rejections) > 1:
        failures.append(f"pool request was rejected {len(rejections)} times")
    if allocations and rejections:
        failures.append("log contains both pool allocation and rejection")
    if not allocations and not rejections:
        return False, ["no D3D11VA fixed-pool allocation or rejection record"]
    if rejections and not allow_rejection:
        failures.append("fixed-pool request was rejected")

    if rejections:
        total, codec, extra, temporal, limit, threads = map(
            int, rejections[0].groups())
        vo_refs = player_hints = None
    else:
        total, codec, threads, extra, vo_refs, player_hints, temporal = map(
            int, allocations[0].groups())
        limit = 64

    if codec != expected_codec:
        failures.append(f"codec base is {codec}, expected {expected_codec}")
    if threads != expected_threads:
        failures.append(f"active frame threads are {threads}, "
                        f"expected {expected_threads}")
    if codec != expected_codec_base + threads:
        failures.append(f"codec base {codec} does not equal "
                        f"{expected_codec_base} + active frame threads {threads}")
    if total != codec + extra - 1:
        failures.append(f"pool total {total} does not equal codec {codec} + "
                        f"extra {extra} - 1")
    if limit != 64:
        failures.append(f"driver limit is {limit}, expected 64")
    if rejections and total <= 64:
        failures.append(f"request was rejected at only {total} surfaces")
    if allocations and not rejections and total > 64:
        failures.append(f"pool was allocated above the limit at {total}")

    if allocations and not rejections:
        expected_extra = max(6, vo_refs + 3) + temporal + player_hints
        if extra != expected_extra:
            failures.append(f"extra is {extra}, expected {expected_extra} "
                            f"from VO {vo_refs}, temporal reserve {temporal} "
                            f"and player hints {player_hints}")

    # total = codec_base + active_threads + extra - 1. Therefore this is
    # the actual number of active frame threads that fits at 64.
    max_active_threads = 64 - (expected_codec_base + extra - 1)
    result = "rejected" if rejections else "allocated"
    print(f"INFO d3d11va pool: result={result} total={total} codec={codec} "
          f"active_frame_threads={threads} extra={extra} temporal={temporal} "
          f"max_active_threads_at_64={max_active_threads}")
    if max_active_threads < expected_threads and not rejections:
        failures.append(f"only {max_active_threads} active frame threads fit "
                        f"at 64, expected {expected_threads}")
    return not failures, failures


def d3d11va_pool_cases(repo: Path, mode: str) -> list[TestCase]:
    """Opt-in real H.264 D3D11VA pool, toggle, and max-reference checks."""
    script = repo / "TOOLS" / "lua" / "d3d12-deinterlace-state.lua"
    common = (
        f"--script={script}", "--geometry=640x360", "--swapchain-depth=2",
        "--hwdec=d3d11va", "--hwdec-threads=4", "--hwdec-codecs=h264",
        "--deinterlace=yes", "--interpolation=no",
        "--script-opts-append=d3d12-deinterlace-state-action=pool-toggle",
    )
    toggle_markers = (
        r"D3D12 deinterlace state: pool filter removed requested",
        r"D3D12 deinterlace state: pool filter reinserted requested",
        r"D3D12 deinterlace state: completed pool toggle",
    )
    forbidden = (
        r"Waiting for keyframe after reinit \(dropping frame\)",
        r"Static surface pool size exceeded",
        r"Attempting next decoding method",
        r"HW-downloading", r"refusing a CPU", r"failed to output frame",
    )
    cases = []
    if mode in ("basic", "all"):
        cases.append(TestCase(
            name="d3d11va-h264-pool-toggle",
            options=(*common, "--vf=setfield=mode=tff"),
            required=(
                r"Allocated a fixed pool of [0-9]+ hw surfaces \(21 for the "
                r"codec including 4 active frame threads,",
                *toggle_markers,
            ),
            forbidden=forbidden,
            post_check=check_d3d11va_pool,
            hardware_hwdec="d3d11va", hardware_pixel_format="d3d11",
            hardware_only=True, frames=None, msg_level="all=v",
        ))
        # Keep the shipped interpolation/VO retention in this separate case.
        # A correct fail-loud rejection confirms the actual-reserve budget
        # behavior; it is not a playback success.
        heavy = (
            "--geometry=640x360", "--swapchain-depth=2",
            "--hwdec=d3d11va", "--hwdec-threads=4", "--hwdec-codecs=h264",
            "--deinterlace=yes", "--vf=setfield=mode=tff",
        )
        cases.append(TestCase(
            name="d3d11va-h264-heavy-budget",
            options=heavy,
            required_any=((
                r"Allocated a fixed pool of [0-9]+ hw surfaces",
                r"Fixed D3D11VA pool needs [0-9]+ surfaces",
            ),),
            forbidden=(r"Static surface pool size exceeded",),
            post_check=lambda text: check_d3d11va_pool(
                text, allow_rejection=True),
            hardware_hwdec="d3d11va", hardware_pixel_format="d3d11",
            allow_hwdec_rejection=True,
            hardware_only=True, frames=30, msg_level="all=v",
        ))
    if mode in ("max-refs", "all"):
        cases.append(TestCase(
            name="d3d11va-h264-max-refs",
            options=(*common, "--vf=setfield=mode=tff"),
            required=(
                r"Allocated a fixed pool of [0-9]+ hw surfaces",
                r"Using 8 past and 8 future frames",
                r"refqueue hold reached 17 frames \(configured maximum 17: "
                r"8 past \+ current \+ 8 future\)",
                *toggle_markers,
            ),
            forbidden=forbidden,
            post_check=check_d3d11va_pool,
            hardware_hwdec="d3d11va", hardware_pixel_format="d3d11",
            hardware_only=True, frames=None, msg_level="all=debug",
        ))
    return cases


def deinterlace_cases(repo: Path) -> list[TestCase]:
    """Mark native GPU frames without touching their pixels, then verify the
    automatic filter chain and full field-rate timing. Real interlaced clips
    are still required for manual visual-quality/performance acceptance.
    """
    script = repo / "TOOLS" / "lua" / "d3d12-deinterlace.lua"
    common = (f"--script={script}", "--geometry=640x360", "--swapchain-depth=2")
    forbidden = (r"HW-downloading", r"D3D12 GPU deinterlacing failed",
                 r"refusing a CPU", r"failed to output frame")
    cases = []
    for name, field, method in (
        ("deinterlace-auto-tff", "tff", "auto"),
        ("deinterlace-auto-bff", "bff", "auto"),
        ("deinterlace-gpu-bwdif", "tff", "bwdif"),
        ("deinterlace-progressive-passthrough", "prog", "auto"),
    ):
        vf = f"setfield=mode={field}"
        options = [*common, "--deinterlace=auto"]
        required = [r"D3D12 deinterlace acceptance: field cadence and GPU output ok",
                    rf"D3D12 deinterlace acceptance: {'25' if field == 'prog' else '50'}\.000 fps progressive, seek/flush ok"]
        forbidden_case = list(forbidden)
        if method == "bwdif":
            vf += ",d3d12vpp=method=bwdif"
            options += ["--deinterlace=no",
                        "--script-opts-append=d3d12-deinterlace-automatic=no"]
            required.append(r"D3D12 deinterlace: GPU BWDIF")
        elif field == "prog":
            options.append("--script-opts-append=d3d12-deinterlace-progressive=yes")
            forbidden_case.append(r"D3D12 deinterlace: (?:native CUSTOM|GPU BWDIF)")
        options.append(f"--vf={vf}")
        cases.append(TestCase(
            name=name, options=tuple(options), required=tuple(required),
            required_any=() if field == "prog" else
                ((r"D3D12 deinterlace: native CUSTOM", r"D3D12 deinterlace: GPU BWDIF"),),
            forbidden=tuple(forbidden_case), hardware_only=True, frames=None,
            msg_level="all=info,d3d12vpp=v,vo/gpu-next=debug,vo/gpu-next/d3d12/libplacebo=debug",
        ))

    state_script = repo / "TOOLS" / "lua" / "d3d12-deinterlace-state.lua"
    state_common = (f"--script={state_script}", "--geometry=640x360",
                    "--swapchain-depth=2")
    cases.extend([
        TestCase(
            name="deinterlace-auto-release-state",
            options=(
                *state_common, "--deinterlace=yes", "--vf=setfield=mode=prog",
                "--script-opts-append=d3d12-deinterlace-state-action=auto-release",
            ),
            required=(
                r"D3D12 deinterlace state: auto requested below threshold",
                r"D3D12 deinterlace state: completed progressive release",
                r"deinterlace: recreated after drain",
                r"deinterlace: released after 120 consecutive progressive frames",
            ),
            forbidden=forbidden, hardware_only=True, frames=None,
            msg_level="all=v",
        ),
        TestCase(
            name="deinterlace-parity-mode-state",
            options=(
                *state_common, "--deinterlace=yes", "--vf=setfield=mode=tff",
                "--script-opts-append=d3d12-deinterlace-state-action=parity-mode",
            ),
            required=(
                r"D3D12 deinterlace state: parity requested",
                r"D3D12 deinterlace state: auto requested",
                r"D3D12 deinterlace state: disable requested",
                r"D3D12 deinterlace state: flagged re-entry requested",
                r"D3D12 deinterlace state: completed parity/mode sequence",
                r"deinterlace: recreated after drain",
            ),
            forbidden=forbidden, hardware_only=True, frames=None,
            msg_level="all=v",
        ),
    ])
    return cases


def vrr_cases(repo: Path) -> list[TestCase]:
    """Variable refresh rate presentation: the declared-rate path engages on
    an eligible tear-capable swapchain, the declared grid reaches the
    scheduler, and disengaging returns to synchronized presentation. WARP
    cannot verify real panel VRR engagement (that stays a manual hardware
    check), but every state transition and log line is covered here."""
    verbose = "all=info,vo/gpu-next=v,vo/gpu-next/d3d12=info"
    pause_script = repo / "TOOLS" / "lua" / "d3d12-vrr-pause.lua"
    return [
        TestCase(
            # yes skips the engagement confirmation: the full present path
            # (sync interval 0 + ALLOW_TEARING), the declared 2x target and
            # the renderer's interpolation suppression must all log.
            name="d3d12-vrr-yes-engage",
            options=(
                "--d3d12-vrr=yes",
                "--geometry=320x180",
            ),
            msg_level=verbose,
            required=(
                r"D3D12 VRR: engaged, declaring [0-9.]+ Hz presentation rate",
                r"VRR presentation active, disabling interpolation",
            ),
            forbidden=(
                r"D3D12 VRR: disengaged",
                r"display did not follow the declared",
            ),
            frames=60,
        ),
        TestCase(
            # auto requires that the display states an adaptive-sync range. The
            # fixture is 24 fps (144/24 is an exact integer cadence), which is the
            # regression: auto must engage without a synthetic min-rate.
            name="d3d12-vrr-auto-engages",
            options=(
                "--d3d12-vrr=auto",
                "--d3d12-test-display-vrr=yes",
                "--geometry=320x180",
            ),
            msg_level="all=info,vo/gpu-next=v,vo/gpu-next/d3d12=v",
            required=(r"D3D12 VRR: engaged, declaring",),
            forbidden=(r"D3D12 VRR: auto not engaging",
                       r"D3D12 VRR: reports are enabled"),
            frames=24,
            simulated_only=True,
        ),
        TestCase(
            # Not with auto: on a slow machine it might write a report and wait for
            # its message to be closed.
            name="d3d12-vrr-report-option",
            options=(
                "--d3d12-vrr=no",
                "--d3d12-vrr-report=yes",
                "--geometry=320x180",
            ),
            msg_level=verbose,
            required=(r"D3D12 VRR: reports are enabled",),
            frames=24,
        ),
        *(TestCase(
            # A numeric range alone is what fixed-rate displays state as well.
            name=f"d3d12-vrr-auto-refuses-{label}",
            options=(
                "--d3d12-vrr=auto",
                f"--d3d12-test-display-vrr={stated}",
                "--geometry=320x180",
            ),
            msg_level="all=info,vo/gpu-next=v,vo/gpu-next/d3d12=v",
            required=(r"D3D12 VRR: auto not engaging",),
            forbidden=(r"D3D12 VRR: engaged",),
            frames=48,
            simulated_only=True,
        ) for label, stated in (("mode-range", "range"), ("no-range", "no"))),
        TestCase(
            # Windows varies the refresh rate and reports 60 Hz: presents don't wait
            # for that, so mpv has to keep the rate, or the video plays too fast.
            name="d3d12-dynamic-refresh-paced",
            options=(
                "--d3d12-vrr=no",
                "--d3d12-test-display-dynamic=60",
                "--geometry=320x180",
            ),
            msg_level="all=info,vo/gpu-next=v,vo/gpu-next/d3d12=v",
            required=(
                r"varies the refresh rate up to 144\.000 Hz, pacing presents at 60\.000",
            ),
            forbidden=(r"not pacing for a dynamic", r"trusting the measured rate",
                       r"vsync clock is unstable"),
            frames=48,
            simulated_only=True,
        ),
        TestCase(
            # Managed VRR has to use the real maximum: 24 fps would only get 48 Hz
            # with the reported 60 Hz.
            name="d3d12-dynamic-refresh-vrr",
            options=(
                "--d3d12-vrr=auto",
                "--d3d12-test-display-dynamic=60",
                "--geometry=320x180",
            ),
            msg_level="all=info,vo/gpu-next=v,vo/gpu-next/d3d12=v",
            required=(
                r"D3D12 VRR: engaged, declaring 72\.\d+ Hz presentation rate "
                r"\(display reported 144\.000 Hz",
            ),
            forbidden=(r"D3D12 VRR: disengaged",),
            frames=48,
            simulated_only=True,
        ),
        TestCase(
            # --display-fps-override replaces the reported rate inside the
            # core (vo.c: update_display_fps), so a declared managed-VRR
            # grid never reaches the display-sync scheduler: it would place
            # its vsync slots on the overridden rate while the pacer
            # presents on the declared one, and the video would run at
            # declared/override of its real speed. The gate must decline,
            # and say so in the trace that answers "why is VRR not
            # engaging?".
            name="d3d12-vrr-fps-override-gate",
            options=(
                "--d3d12-vrr=yes",
                "--display-fps-override=1000",
                "--geometry=320x180",
            ),
            msg_level="all=info,vo/gpu-next=v,vo/gpu-next/d3d12=v",
            required=(
                r"D3D12 VRR: not engaging \(.*fps_override=1",
            ),
            forbidden=(
                r"D3D12 VRR: engaged",
            ),
            frames=30,
        ),
        TestCase(
            # Managed VRR is a display-sync mechanism: the declared rate only
            # becomes real because the scheduler places m whole vsync slots
            # per video frame on it. Without display sync nothing consumes
            # it, the pacer degenerates to a no-op, and the declared rate is
            # left standing as a display-rate report m times the truth. The
            # trace must name that gate - the eligibility inputs the core
            # only produces under display sync (the ideal frame duration)
            # would block engagement anyway, so the point here is that the
            # state machine sees and reports the reason.
            name="d3d12-vrr-video-sync-gate",
            options=(
                "--d3d12-vrr=yes",
                "--video-sync=audio",
                "--geometry=320x180",
            ),
            msg_level="all=info,vo/gpu-next=v,vo/gpu-next/d3d12=v",
            required=(
                r"D3D12 VRR: not engaging \(.*display_synced=0",
            ),
            forbidden=(
                r"D3D12 VRR: engaged",
            ),
            frames=30,
        ),
        TestCase(
            # Pausing has to leave the declared grid: a paused frame has no
            # cadence to declare (the paused panel floor itself is covered by
            # the d3d12-pause-refresh cases). The script asserts the display-vrr-active property directly (so the
            # case fails even if the log wording changes) and the post-check
            # pins the transition order, which is what proves the forced
            # present on pause actually happens - the suspension decision is
            # made in the present path, and a paused player may never present
            # again on its own.
            name="d3d12-vrr-pause-suspend",
            options=(
                "--d3d12-vrr=yes",
                f"--script={pause_script}",
                "--loop-file=inf",
                "--geometry=320x180",
            ),
            msg_level="all=info,vo/gpu-next=v,vo/gpu-next/d3d12=v",
            frames=None,
            required=(r"D3D12 VRR pause: completed",),
            forbidden=(
                r"D3D12 VRR pause: FAIL",
            ),
            post_check=check_vrr_pause_suspend,
        ),
        TestCase(
            # Frame generation owns the temporal path; VRR must not fight it.
            name="d3d12-vrr-frame-gen-gate",
            options=(
                "--d3d12-vrr=yes",
                "--frame-gen=blend",
                "--geometry=320x180",
            ),
            msg_level=verbose,
            required=(
                r"Frame generation active, disabling interpolation",
            ),
            forbidden=(
                r"D3D12 VRR: engaged",
            ),
            frames=30,
        ),
    ]


def post_seek_avsync_case(repo: Path) -> TestCase:
    script = repo / "TOOLS" / "lua" / "d3d12-post-seek-avsync.lua"
    return TestCase(
        name="post-seek-avsync",
        options=(f"--script={script}",),
        forbidden=(
            r"D3D12 post-seek-avsync: FAIL",
            r"Audio/Video desynchronisation detected",
        ),
        required=(r"D3D12 post-seek-avsync: completed",),
        post_check=check_post_seek_avsync,
        frames=None,
        hardware_only=True,
        audio=True,
    )


def check_no_resize_compiles(combined: str) -> tuple[bool, list[str]]:
    """Fail if an EWA pass is compiled for a new size.

    The first resize in each state may compile something: it settles the swapchain
    output format/colorspace, and pausing changes how frames are cached.
    """
    lines = _vrr_scan_lines(combined)
    windows = (("playing step 1 ok", "playing ok"),
               ("paused step 1 ok", "paused ok"))
    marks = {}
    for index, line in enumerate(lines):
        mark = re.search(r"D3D12 ewa resize: (.* ok)$", line.rstrip())
        if mark:
            marks.setdefault(mark.group(1), index)
    if any(mark not in marks for window in windows for mark in window):
        return False, ["missing resize markers for compile window"]

    hits = []
    source_start = None
    for index, line in enumerate(lines):
        if "shader source:" in line or "D3D12 HLSL source:" in line:
            source_start = index
        if "Compiled new pass (cache miss)" not in line or source_start is None:
            continue
        if not any(marks[start] < index < marks[end] for start, end in windows):
            continue
        # Only EWA polar recompiles are regressions here. Small OSD/frame
        # mixer/dither passes may legitimately rebuild on layout changes and
        # are covered by their own startup handling.
        if any("pl_shader_sample_polar" in text or "polar_sample_dynamic" in text
               for text in lines[source_start:index]):
            hits.append(line.strip())
    return not hits, ["render pass compiled during resize window: " + hit
                      for hit in hits]


def check_auto_swapchain_format(combined: str) -> tuple[bool, list[str]]:
    """The auto output format must follow the desktop bit depth.

    A >8 bpc desktop (e.g. "10 bpc" in the driver control panel) must yield a
    10-bit swapchain; an 8-bit desktop keeps the 8-bit default. WARP accepts
    either outcome: it may lack R10G10B10A2 display support and legitimately
    fall back to 8-bit even on a 10-bit desktop.
    """
    depth = re.search(r"Windows HDR auto-detect:.*?(\d+)-bit,",
                      combined, re.IGNORECASE | re.MULTILINE)
    if not depth:
        return False, ["desktop bit depth was not reported"]
    bits = int(depth.group(1))
    want = (r"D3D12 swapchain: format R10G10B10A2_UNORM" if bits > 8
            else r"D3D12 swapchain: format R8G8B8A8_UNORM")
    if re.search(want, combined, re.IGNORECASE | re.MULTILINE):
        return True, []
    warp = re.search(r"Direct3D 12 device:.*?(WARP|Basic Render Driver)",
                     combined, re.IGNORECASE | re.MULTILINE)
    if bits > 8 and warp and re.search(
            r"D3D12 swapchain: format R8G8B8A8_UNORM",
            combined, re.IGNORECASE | re.MULTILINE):
        return True, []
    return False, [
        f"auto swapchain format did not follow the {bits}-bit desktop",
    ]


def check_no_startup_underrun(combined: str) -> tuple[bool, list[str]]:
    """Fail if the render queue underruns during playback.

    Only underruns between the "starting video playback" marker and
    end-of-file count. After EOF the drained queue routinely underruns while
    the VO tears down (display-resample presents the last frames and then
    exits); flagging those produced flaky CI failures on slow WARP runners
    (e.g. an underrun at t=19.8 after EOF at t=19.0) without any playback
    problem.
    """
    start = None
    for match in re.finditer(
        r"^\[\s*(\d+\.\d+)\][^\n]*starting video playback",
        combined,
        re.MULTILINE,
    ):
        start = float(match.group(1))
        break
    if start is None:
        return False, ["missing starting video playback marker"]

    end = None
    for match in re.finditer(
        r"^\[\s*(\d+\.\d+)\][^\n]*(?:EOF (?:reached|code)|"
        r"Exiting\.\.\. \(End of file\))",
        combined,
        re.MULTILINE,
    ):
        end = float(match.group(1))
        break

    hits = []
    for match in re.finditer(
        r"^\[\s*(\d+\.\d+)\][^\n]*Render queue underrun",
        combined,
        re.MULTILINE,
    ):
        timestamp = float(match.group(1))
        if timestamp >= start and (end is None or timestamp < end):
            hits.append(match.group(0).strip())
    if hits:
        return False, ["render queue underrun during playback: " + hit
                       for hit in hits]
    return True, []


def check_display_clock(combined: str) -> tuple[bool, list[str]]:
    """A wrong --display-fps-override must not replace the clock of the display.

    A slow machine misses refreshes. This makes playback fall behind the display, but
    it can't exceed the display unless it follows the override. The simulated display
    has an exact clock, no matter how many refreshes were missed.
    """
    simulated = re.search(r"simulated ([0-9.]+) Hz display", combined)
    reported = simulated or re.search(r"display-fps:\s*([0-9.]+)", combined)
    measured = re.findall(r"D3D12 display sync: measured\s+([0-9.]+)\s+Hz", combined)
    estimated = re.findall(r"D3D12 sync:.*estimated\s+([0-9.]+)\s+Hz", combined)
    if not reported or not measured or not estimated:
        return False, ["missing the reported, measured or estimated display rate"]
    display, clock, playback = map(
        float, (reported.group(1), measured[-1], estimated[-1]))
    failures = []
    lowest = 0.99 * display if simulated else 0
    highest = (1.01 if simulated else 1.05) * display
    if not lowest < clock < highest:
        failures.append(f"measured {clock:.3f} Hz on a {display:.3f} Hz display")
    if not 0 < playback <= 1.15 * display:
        failures.append(f"playback runs at {playback:.3f} Hz on a "
                        f"{display:.3f} Hz display")
    return not failures, failures


def check_vsync_rate_converged(combined: str) -> tuple[bool, list[str]]:
    """The measured display-sync clock must converge to the real display
    refresh rate even when --display-fps-override is deliberately wrong."""
    failures: list[str] = []
    reported = None
    m = re.search(r"display-fps:\s*([0-9.]+)", combined)
    if m:
        reported = float(m.group(1))
    estimated = None
    matches = re.findall(r"D3D12 sync:.*estimated\s+([0-9.]+)\s+Hz",
                         combined)
    if matches:
        estimated = float(matches[-1])
    measured = None
    matches = re.findall(r"D3D12 display sync: measured\s+([0-9.]+)\s+Hz",
                         combined)
    if matches:
        measured = float(matches[-1])

    if reported is None:
        failures.append("missing reported display-fps log line")
    if measured is None:
        failures.append("missing measured display rate from the D3D12 "
                        "context")
    if estimated is None:
        failures.append("missing estimated display rate from stats overlay")

    if reported is not None and measured is not None:
        # The estimator tracks the true vblank rate (independent of present
        # load); a locked-in 2x/1/2x clock shows up here directly.
        if abs(measured - reported) / reported > 0.05:
            failures.append(
                f"measured {measured:.3f} Hz diverged from reported "
                f"{reported:.3f} Hz")
    if reported is not None and estimated is not None:
        # The playback clock follows the (real) sample stream, i.e. the
        # achieved presentation rate. Under GPU overload/occlusion that can
        # be a few percent below the display rate, so allow 15%: still
        # catches whole-factor clock errors with a wide margin.
        if abs(estimated - reported) / reported > 0.15:
            failures.append(
                f"estimated {estimated:.3f} Hz diverged from reported "
                f"{reported:.3f} Hz")
    return not failures, failures


def ewa_resize_case(repo: Path, display_synced: bool = False) -> TestCase:
    """Interpolation blends as many frames as there are at the time of a refresh,
    and stops if the GPU is too slow. Each of this can need another shader, so the
    functional case shows every frame once."""
    script = repo / "TOOLS" / "lua" / "d3d12-ewa-resize.lua"
    sync = (
        "--video-sync=display-resample",
        "--interpolation=yes",
        "--interpolation-threshold=-1",
        "--tscale=sphinx",
    ) if display_synced else (
        "--video-sync=audio",
        "--interpolation=no",
    )
    return TestCase(
        name=("display-timing-ewa-resize-interpolation" if display_synced
              else "ewa-resize-no-recompile"),
        options=(
            "--loop-file=inf",
            f"--script={script}",
            "--geometry=480x270",
            "--d3d12-output-format=rgba8",
            "--d3d12-output-csp=srgb",
            "--scale=ewa_lanczos",
            "--cscale=bilinear",
            "--dscale=ewa_lanczos",
            "--scale-antiring=0.6",
            "--dscale-antiring=0.6",
            *sync,
        ),
        required=(
            r"D3D12 ewa resize: playing ok",
            r"D3D12 ewa resize: paused ok",
            r"D3D12 ewa resize: completed",
        ),
        forbidden=(r"D3D12 ewa resize: FAIL",),
        post_check=check_no_resize_compiles,
        frames=None,
        measurement=display_synced,
    )


def display_timing_cases(repo: Path) -> list[TestCase]:
    """What only shows on a real display in real time.

    A machine that is busy with something else really does miss refreshes, so these
    can not be reliable tests. They are reported, but do not decide the result. The
    logic behind them has unit tests with a simulated clock: test/paused_refresh.c,
    test/d3d12_vrr.c, test/dxgi_vsync.c, test/late_frames.c.
    """
    verbose = "all=info,vo/gpu-next=v,vo/gpu-next/d3d12=v"
    pause_script = repo / "TOOLS" / "lua" / "d3d12-pause-refresh.lua"
    interpolation = (
        "--video-sync=display-resample",
        "--interpolation=yes",
        "--interpolation-threshold=-1",
        "--d3d12-vrr=no",
    )
    return [
        TestCase(
            name="display-timing-paused-refresh",
            options=(
                "--d3d12-vrr-pause-refresh=yes",
                f"--script={pause_script}",
                "--script-opts-append=d3d12-pause-refresh-hold=1.5",
                "--loop-file=inf",
                "--geometry=320x180",
                "--d3d12-vrr=no",
            ),
            msg_level=verbose,
            frames=None,
            required=(r"D3D12 pause refresh: done",),
            post_check=check_pause_refresh_cadence,
            measurement=True,
        ),
        TestCase(
            name="display-timing-interpolation-underrun",
            options=(*interpolation, "--geometry=640x360", "--tscale=mitchell"),
            post_check=check_no_startup_underrun,
            frames=48,
            measurement=True,
        ),
        TestCase(
            # 1:1 without a scaler, or WARP is too slow at any time.
            name="display-timing-fps-override",
            options=(*interpolation, "--geometry=320x180", "--tscale=bicubic",
                     "--display-fps-override=1000"),
            post_check=check_vsync_rate_converged,
            # Hundreds of samples for the average from 60 Hz upwards.
            frames=120,
            measurement=True,
        ),
        TestCase(
            # A sync-interval-0 present never blocks. Without pacing the render loop
            # free-runs: panel at maximum refresh, declared slots collapsing into
            # bursts.
            name="display-timing-vrr-paced",
            options=("--d3d12-vrr=yes", "--geometry=320x180"),
            msg_level=verbose,
            post_check=check_vrr_presents_paced,
            frames=96,
            measurement=True,
        ),
        TestCase(
            # auto measures whether the display follows the presents. This takes up to
            # 3 s after engaging.
            name="display-timing-vrr-auto",
            options=("--d3d12-vrr=auto", "--d3d12-vrr-focus-only=no",
                     "--geometry=320x180"),
            msg_level=verbose,
            required_any=(
                (r"D3D12 VRR: display (locked at|follows the presents)",
                 r"D3D12 VRR: auto not engaging"),
            ),
            post_check=check_vrr_auto_transition,
            # "VRR may be disabled for mpv in the driver profile"
            environment_skip=(
                (r"D3D12 VRR: display did not follow the declared "
                 r"[0-9.]+ Hz \(measured",
                 "the display driver does not vary the refresh rate for this "
                 "application"),
            ),
            frames=144,
            measurement=True,
            needs_screen=True,
        ),
        ewa_resize_case(repo, display_synced=True),
    ]


def transition_case(repo: Path, count: int) -> TestCase:
    script = repo / "TOOLS" / "lua" / "d3d12-playlist-transition.lua"
    required = tuple(
        rf"D3D12 transition: file {index}/{count} native .* ok"
        for index in range(1, count + 1)
    )
    return TestCase(
        name="codec-resolution-pixfmt-transitions",
        options=(
            f"--script={script}",
            f"--script-opts-append=d3d12-playlist-transition-count={count}",
        ),
        required=(*required, r"D3D12 transition: completed"),
        forbidden=(r"D3D12 transition: FAIL",),
        frames=None,
    )


def find_matches(patterns: Iterable[str], text: str) -> list[str]:
    return [pattern for pattern in patterns
            if re.search(pattern, text, re.IGNORECASE | re.MULTILINE)]


def parse_scales(text: str) -> list[tuple[float, float]]:
    return [(float(x), float(y)) for x, y in re.findall(
        r"Video scale:\s*([0-9]+(?:\.[0-9]+)?)/([0-9]+(?:\.[0-9]+)?)",
        text,
    )]


def scale_matches(case: TestCase, scales: list[tuple[float, float]]) -> bool:
    if case.scale_direction == "up":
        return any(x > 1.05 or y > 1.05 for x, y in scales)
    if case.scale_direction == "down":
        return any(x < 0.95 or y < 0.95 for x, y in scales)
    return True


def case_patterns(case: TestCase, hardware: bool) -> tuple[list[str], list[str]]:
    """What the log of a case must and must not contain."""
    required = [
        r"Direct3D 12 device:",
        r"max_group_threads:\s+1024",
        r"D3D12 swapchain:",
        r"D3D12 presentation: sync interval 1, VRR/tearing (blocked|capable)",
        r"D3D12 stats overlay: visible",
        rf"VO: \[{re.escape(case.vo)}\]",
        *case.required,
    ]
    if hardware and not case.allow_hwdec_rejection:
        required += [
            rf"Using hardware decoding \({re.escape(case.hardware_hwdec)}\)",
            rf"VO: \[[^]]+\].*{re.escape(case.hardware_pixel_format)}"
            r"\[(?:nv12|p010|p012)\]",
        ]
    if case.frames is not None:
        required.append(rf"D3D12 acceptance: {case.frames} frames shown")
    forbidden_patterns = [
        *DEFAULT_FORBIDDEN,
        r"D3D12 stats overlay: FAIL",
        *case.forbidden,
    ]
    if hardware:
        forbidden_patterns += [
            r"Native D3D12VA is disabled on WARP",
            r"Using hardware decoding \(d3d12va-copy\)",
            r"Downloading hardware frames",
        ]
    return required, forbidden_patterns


class CaseWatch:
    """Ends a case as soon as its log has everything that is required.

    Running for a fixed time or number of frames instead means that a busy machine
    can get to the end before a script, the measured refresh rate or a state change
    did. If something is really missing, the case ends with the media file.
    """

    def __init__(self, case: TestCase, required: list[str], log_path: Path,
                 stop_path: Path) -> None:
        self.case = case
        self.missing = list(required)
        self.alternatives = list(case.required_any)
        self.log_path = log_path
        self.stop_path = stop_path
        self.data = b""
        self.stopped = False

    def poll(self) -> None:
        if self.stopped:
            return
        try:
            with self.log_path.open("rb") as stream:
                stream.seek(len(self.data))
                new = stream.read()
        except OSError:
            return
        # Leave a line that is still being written for the next time.
        new = new[:new.rfind(b"\n") + 1]
        if not new:
            return
        # Patterns can span a few lines.
        text = (self.data[-4096:] + new).decode("utf-8", errors="replace")
        self.data += new
        self.missing = [p for p in self.missing if not find_matches([p], text)]
        self.alternatives = [a for a in self.alternatives
                             if not find_matches(a, text)]
        if self.complete():
            self.stop_path.write_text("", encoding="utf-8")
            self.stopped = True

    def complete(self) -> bool:
        if self.missing:
            return False
        text = self.data.decode("utf-8", errors="replace")
        if self.case.environment_skip and find_matches(
                [pattern for pattern, _ in self.case.environment_skip], text):
            return True
        if self.alternatives or not scale_matches(self.case, parse_scales(text)):
            return False
        # A measurement is judged once, no matter what the result is.
        return (self.case.measurement or not self.case.post_check or
                self.case.post_check(text)[0])


def run_case(mpv: Path, media: Path, case: TestCase, mode: str,
             log_path: Path, timeout: float, repo: Path) -> dict[str, object]:
    hardware = mode == "hardware"
    msg_level = case.msg_level or (
        "all=warn,vd=info,cplayer=info,vo/gpu-next=trace,vo/gpu=trace,"
        "vo/gpu-next/d3d12/libplacebo=debug,"
        "vo/gpu/d3d12/libplacebo=debug"
    )
    # Written by CaseWatch, and read by the overlay script to quit.
    stop_path = log_path.with_suffix(".stop")
    log_path.unlink(missing_ok=True)
    stop_path.unlink(missing_ok=True)
    overlay_script = repo / "TOOLS" / "lua" / "d3d12-stats-overlay.lua"
    command = [
        str(mpv),
        "--no-config",
        *shipped_default_args(repo),
        "--audio=auto" if case.audio else "--audio=no",
        "--osd-level=0",
        "--force-window=immediate",
        "--input-default-bindings=no",
        "--input-cursor=no",
        f"--vo={case.vo}",
        "--gpu-api=d3d12",
        "--gpu-context=d3d12",
        "--d3d12-sync-interval=1",
        f"--d3d12-warp={'no' if hardware else 'yes'}",
        f"--hwdec={case.hardware_hwdec if hardware else 'no'}",
        "--gpu-debug=yes",
        f"--script={overlay_script}",
        f"--script-opts-append=d3d12-stats-overlay-stop_file={stop_path}",
        f"--script-opts-append=d3d12-stats-overlay-frames={case.frames or 0}",
        f"--msg-level={msg_level}",
        f"--log-file={log_path}",
        *(() if hardware or case.measurement else SIMULATED_DISPLAY),
        *case.options,
        *extra_mpv_args(),
        str(case.media or media),
    ]
    required, forbidden_patterns = case_patterns(case, hardware)
    watch = CaseWatch(case, required, log_path, stop_path)
    exit_code, timed_out, output, duration, cpu = run_process(
        command, timeout, watch.poll)
    stop_path.unlink(missing_ok=True)
    log_text = ""
    if log_path.is_file():
        log_text = log_path.read_text(encoding="utf-8", errors="replace")
    combined = log_text + "\n" + output

    # An unobservable host condition is a skip with the evidence in the
    # report, not a failure and not a quiet pass. Only a clean exit can take
    # this path: a crash or timeout keeps its failure.
    if exit_code == 0 and not timed_out:
        for pattern, reason in case.environment_skip:
            if re.search(pattern, combined, re.IGNORECASE | re.MULTILINE):
                print(f"SKIP {case.name}: {reason}")
                return {
                    "name": case.name,
                    "media": str(media),
                    "vo": case.vo,
                    "passed": True,
                    "skipped": True,
                    "reason": reason,
                    "environment_skip_evidence": pattern,
                    "exit_code": exit_code,
                    "duration_seconds": duration,
                    "process_cpu": cpu,
                    "log": str(log_path),
                    "command": command,
                }

    missing = [
        pattern for pattern in required
        if not re.search(pattern, combined, re.IGNORECASE | re.MULTILINE)
    ]
    missing_any = []
    for alternatives in case.required_any:
        if not find_matches(alternatives, combined):
            missing_any.append(list(alternatives))

    forbidden_hits = find_matches(forbidden_patterns, combined)

    scales = parse_scales(combined)
    scale_ok = scale_matches(case, scales)

    post_failures: list[str] = []
    # What CaseWatch has accepted stays accepted: the player may still write a few
    # lines while it quits.
    if case.post_check and (case.measurement or not watch.stopped):
        _, post_failures = case.post_check(combined)

    device = re.search(r"Direct3D 12 device:\s*([^\r\n]+)", combined)
    passed = (exit_code == 0 and not timed_out and not missing and
              not missing_any and not forbidden_hits and scale_ok and
              not post_failures)
    return {
        "name": case.name,
        "media": str(media),
        "vo": case.vo,
        "passed": passed,
        "exit_code": exit_code,
        "timed_out": timed_out,
        "duration_seconds": duration,
        "process_cpu": cpu,
        "device": device.group(1).strip() if device else None,
        "scales": scales,
        "scale_direction": case.scale_direction,
        "scale_direction_passed": scale_ok,
        "post_check_failures": post_failures,
        "missing_required": missing,
        "missing_required_alternatives": missing_any,
        "forbidden_hits": forbidden_hits,
        "log": str(log_path),
        "command": command,
        "console_tail": output[-8000:],
    }


def system_cpu_seconds() -> tuple[float, float] | None:
    """CPU time that all processors were busy for, and that they have had."""
    if sys.platform != "win32":
        return None
    idle, kernel, user = (ctypes.c_ulonglong() for _ in range(3))
    if not ctypes.windll.kernel32.GetSystemTimes(
            ctypes.byref(idle), ctypes.byref(kernel), ctypes.byref(user)):
        return None
    total = kernel.value + user.value  # kernel includes idle
    return (total - idle.value) / 1e7, total / 1e7


class PresentControl:
    """test/present_control.c, which does nothing but present on each refresh."""

    def __init__(self, path: Path) -> None:
        self.proc = subprocess.Popen(
            [str(path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, encoding="utf-8",
            errors="replace",
        ) if path.is_file() else None

    def finish(self) -> dict[str, float] | None:
        if not self.proc:
            return None
        try:
            output, _ = self.proc.communicate(timeout=60)  # closes stdin
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.communicate()
            return None
        match = re.search(r"(\d+) presents in ([0-9.]+) s \(([0-9.]+) Hz, "
                          r"longest gap ([0-9.]+) ms\)", output)
        cpu = process_cpu_metrics(self.proc, 1.0)
        if self.proc.returncode or not match:
            return None
        return {
            "presents": int(match.group(1)),
            "rate_hz": float(match.group(3)),
            "longest_gap_ms": float(match.group(4)),
            "cpu_seconds": cpu["total_seconds"] if cpu else 0.0,
        }


# Other programs may use this much of the CPU before a bad measurement stops
# meaning anything. All programs together, including mpv with WARP, may use more.
TIMING_MAX_OTHER_CPU = 0.15
TIMING_MAX_TOTAL_CPU = 0.85


def timing_doubts(display_hz: float | None, control: dict[str, float] | None,
                  other_cpu: float | None, total_cpu: float | None) -> list[str]:
    """Why a bad measurement may be the fault of the machine."""
    doubts = []
    if not control:
        doubts.append("no control measurement (build/test/present-control.exe)")
    elif not display_hz:
        doubts.append("the refresh rate of the display is unknown")
    elif control["rate_hz"] < 0.97 * display_hz:
        doubts.append(f"the control only reached {control['rate_hz']:.1f} Hz of "
                      f"{display_hz:.1f} Hz")
    if other_cpu is None or total_cpu is None:
        doubts.append("the CPU load is unknown")
    else:
        if other_cpu > TIMING_MAX_OTHER_CPU:
            doubts.append(f"other programs used {other_cpu:.0%} of the CPU")
        if total_cpu > TIMING_MAX_TOTAL_CPU:
            doubts.append(f"the CPU was busy for {total_cpu:.0%} of the time")
    return doubts


def measure_display_timing(mpv: Path, media: Path, case: TestCase, mode: str,
                           log_path: Path, timeout: float,
                           repo: Path) -> dict[str, object]:
    # mpv.com is only a wrapper, and the CPU time of its child is unknown.
    exe = mpv.with_suffix(".exe")
    before = system_cpu_seconds()
    control_process = PresentControl(mpv.parent / "test" / "present-control.exe")
    result = run_case(exe if exe.is_file() else mpv, media, case, mode, log_path,
                      timeout, repo)
    control = control_process.finish()
    after = system_cpu_seconds()

    other_cpu = total_cpu = None
    cpu = result.get("process_cpu")
    if before and after and after[1] > before[1] and isinstance(cpu, dict):
        available = after[1] - before[1]
        own = cpu["total_seconds"] + (control or {}).get("cpu_seconds", 0.0)
        total_cpu = (after[0] - before[0]) / available
        other_cpu = max(after[0] - before[0] - own, 0.0) / available
    log = log_path.read_text(encoding="utf-8", errors="replace") \
        if log_path.is_file() else ""
    display = re.search(r"display-fps:\s*([0-9.]+)", log)

    doubts = timing_doubts(float(display.group(1)) if display else None, control,
                           other_cpu, total_cpu)
    if result.get("skipped"):
        verdict, reasons = "inconclusive", [str(result["reason"])]
    elif result["passed"]:
        verdict, reasons = "ok", []
    else:
        verdict = "inconclusive" if doubts else "failed"
        reasons = [str(reason) for key in
                   ("post_check_failures", "missing_required",
                    "missing_required_alternatives", "forbidden_hits")
                   for reason in result.get(key, [])] + doubts
        if result.get("timed_out") or result.get("exit_code"):
            reasons.append(f"exit code {result.get('exit_code')}, timed out: "
                           f"{result.get('timed_out')}")
    print(f"TIMING {verdict} {case.name}" +
          "".join(f"\n    {reason}" for reason in reasons))
    return {
        "name": case.name,
        "verdict": verdict,
        "reasons": reasons,
        "control": control,
        "other_cpu_share": other_cpu,
        "total_cpu_share": total_cpu,
        "duration_seconds": result["duration_seconds"],
        "log": str(log_path),
        "command": result["command"],
    }


def run_benchmark(mpv: Path, media: Path, label: str, profile: str,
                  logs: Path, repo: Path, seconds: float, warmup: float,
                  timeout: float, require_hdr_output: bool) -> dict[str, object]:
    report_path = logs / f"benchmark-{slug(label)}-{profile}.json"
    log_path = logs / f"benchmark-{slug(label)}-{profile}.log"
    script = repo / "TOOLS" / "lua" / "d3d12-benchmark.lua"
    overlay_script = repo / "TOOLS" / "lua" / "d3d12-stats-overlay.lua"
    quality = []
    if profile == "quality":
        quality = [
            "--scale=ewa_lanczos",
            "--cscale=ewa_lanczos",
            "--dscale=ewa_lanczos",
            "--scale-antiring=0.8",
            "--cscale-antiring=0.8",
            "--dscale-antiring=0.8",
            "--tone-mapping=bt.2390",
            "--hdr-compute-peak=yes",
            "--video-sync=display-resample",
            "--interpolation=yes",
            "--interpolation-threshold=-1",
            "--tscale=mitchell",
            "--hwdec-extra-frames=16",
        ]
    elif profile == "startup":
        # Startup profile validates the shipped defaults file: the renderer
        # options come from etc/mpv-d3d12.conf (injected below) and only
        # test-specific tweaks stay explicit. It measures from the very
        # first frame, with no warmup.
        quality = [
            "--interpolation-threshold=-1",
            "--hdr-compute-peak=yes",
            "--hwdec-extra-frames=16",
        ]
    measured_seconds = max(seconds - warmup, 0.1)
    command = [
        str(mpv), "--no-config", *shipped_default_args(repo),
        "--audio=auto", "--osd-level=1",
        "--force-window=immediate", "--input-default-bindings=no",
        "--input-cursor=no", "--vo=gpu-next", "--gpu-api=d3d12",
        "--gpu-context=d3d12", "--d3d12-sync-interval=1",
        "--d3d12-warp=no", "--hwdec=d3d12va", "--gpu-debug=no",
        "--msg-level=all=warn,cplayer=info,vo/gpu-next/d3d12=info",
        "--loop-file=inf",
        "--video-start-prefill=auto",
        "--video-start-prefill-wait=0.25",
        f"--script={script}",
        f"--script={overlay_script}",
        "--script-opts="
        f"d3d12-benchmark-output={report_path},"
        f"d3d12-benchmark-warmup={warmup},"
        f"d3d12-benchmark-duration={measured_seconds}",
        f"--log-file={log_path}",
        *quality,
        *extra_mpv_args(),
        str(media),
    ]
    exit_code, timed_out, output, duration, cpu = run_process(command, timeout)

    data: dict[str, object] | None = None
    parse_error = None
    try:
        data = json.loads(report_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        parse_error = str(exc)

    failures = []
    log_text = ""
    if log_path.is_file():
        log_text = log_path.read_text(encoding="utf-8", errors="replace")
    combined = log_text + "\n" + output
    required_log = (
        r"Direct3D 12 device:",
        r"max_group_threads:\s+1024",
        r"D3D12 presentation: sync interval 1, VRR/tearing (blocked|capable)",
        r"D3D12 stats overlay: visible",
        r"Using hardware decoding \(d3d12va\)",
        r"VO: \[gpu-next\].*d3d12\[(?:nv12|p010|p012)\]",
    )
    missing_log = [
        pattern for pattern in required_log
        if not re.search(pattern, combined, re.IGNORECASE | re.MULTILINE)
    ]
    forbidden_log = find_matches((
        *DEFAULT_FORBIDDEN,
        r"D3D12 stats overlay: FAIL",
        r"Using hardware decoding \(d3d12va-copy\)",
        r"Downloading hardware frames",
    ), combined)
    if missing_log:
        failures.append("missing required D3D12/D3D12VA log markers")
    if forbidden_log:
        failures.append("forbidden device/copy diagnostics in benchmark log")
    if profile == "startup":
        if re.search(r"video start prefill: not ready", combined,
                     re.IGNORECASE):
            failures.append("startup prefill timed out before playback start")
    if exit_code != 0:
        failures.append(f"mpv exit code {exit_code}")
    if timed_out:
        failures.append("timeout")
    if data is None:
        failures.append("missing or invalid benchmark JSON")
    else:
        if data.get("vo") != "gpu-next":
            failures.append(f"vo is {data.get('vo')!r}, expected 'gpu-next'")
        if data.get("gpu_api") != "d3d12":
            failures.append(
                f"gpu API is {data.get('gpu_api')!r}, expected 'd3d12'",
            )
        if data.get("gpu_context") != "d3d12":
            failures.append(
                "gpu context is "
                f"{data.get('gpu_context')!r}, expected 'd3d12'",
            )
        if data.get("hwdec") != "d3d12va":
            failures.append(
                f"hwdec is {data.get('hwdec')!r}, expected 'd3d12va'",
            )
        if data.get("pixel_format") != "d3d12":
            failures.append(
                "pixel format is "
                f"{data.get('pixel_format')!r}, expected 'd3d12'",
            )
        if data.get("hardware_pixel_format") not in ("nv12", "p010", "p012"):
            failures.append(
                "underlying hardware pixel format is "
                f"{data.get('hardware_pixel_format')!r}, expected "
                "NV12/P010/P012",
            )
        if data.get("decoder_dropped_frames") != 0:
            failures.append("decoder dropped frames are non-zero")
        if data.get("output_dropped_frames") != 0:
            failures.append("output dropped frames are non-zero")
        if data.get("counter_properties_valid") is not True:
            failures.append("one or more frame counters were unavailable")
        if data.get("stats_overlay_visible") is not True:
            failures.append("stats overlay was not continuously visible")
        if data.get("audio_track_present") and not data.get("audio_active"):
            failures.append("input has audio but no active audio output")
        sample_count = data.get("sample_count")
        if not isinstance(sample_count, (int, float)) or sample_count < 30:
            failures.append("fewer than 30 GPU timing samples")
        if data.get("timing_model") != \
                "sum_pass_quantiles_fresh_plus_redraw":
            failures.append("benchmark did not include fresh/redraw timings")
        if data.get("timing_history_gaps") != 0:
            failures.append("GPU timing history contained collection gaps")
        fresh_count = data.get("fresh_sample_count")
        if not isinstance(fresh_count, (int, float)) or fresh_count < 30:
            failures.append("fewer than 30 fresh-frame GPU timing samples")
        ratio = data.get("p95_frame_interval_ratio")
        if not isinstance(ratio, (int, float)) or ratio >= 0.8:
            failures.append(
                f"p95/frame interval ratio {ratio!r} is not below 0.8",
            )
        acceptance = data.get("acceptance")
        if not isinstance(acceptance, dict) or (
            not acceptance.get("passed") and profile != "startup"
        ):
            failures.append("benchmark acceptance summary is not passed")
        if profile in ("baseline", "startup"):
            # The baseline and startup profiles run on the shipped defaults:
            # their renderer options must be exactly what mpv-d3d12.conf
            # specifies (baseline has no overrides at all; startup only adds
            # interpolation-threshold / hdr-compute-peak / hwdec-extra-frames).
            failures += renderer_option_failures(
                data.get("renderer_options"), SHIPPED_DEFAULT_RENDERER)
        if profile == "quality":
            failures += renderer_option_failures(data.get("renderer_options"), {
                "scale": "ewa_lanczos",
                "cscale": "ewa_lanczos",
                "dscale": "ewa_lanczos",
                "scale_antiring": 0.8,
                "cscale_antiring": 0.8,
                "dscale_antiring": 0.8,
                "video_sync": "display-resample",
                "interpolation": "yes",
                "tscale": "mitchell",
                "tone_mapping": "bt.2390",
                "peak_detect": "yes",
            })
            if data.get("display_sync_active") is not True:
                failures.append("display-resample did not become active")
            if data.get("vo_delayed_frames") != 0:
                failures.append("display-resample reported delayed frames")
            if data.get("mistimed_frames") != 0:
                failures.append("display-resample reported mistimed frames")
            redraw_count = data.get("redraw_sample_count")
            if not isinstance(redraw_count, (int, float)) or \
                    redraw_count < 30:
                failures.append(
                    "display-resample reported fewer than 30 redraw timings",
                )
        if profile == "startup":
            if data.get("display_sync_active") is not True:
                failures.append("display-resample did not become active")
            if data.get("vo_delayed_frames") != 0:
                failures.append("startup reported delayed frames")
            if data.get("mistimed_frames") != 0:
                failures.append("startup reported mistimed frames")
        if require_hdr_output:
            video_params = data.get("video_params")
            if not isinstance(video_params, dict) or \
                    video_params.get("gamma") not in ("pq", "hlg"):
                failures.append("input did not expose HDR transfer metadata")
            hdr_pattern = (
                r"D3D12 swapchain: format "
                r"(?:R10G10B10A2_UNORM, color space 12|"
                r"R16G16B16A16_FLOAT, color space 1)"
            )
            if not re.search(hdr_pattern, combined, re.IGNORECASE):
                failures.append("native HDR10/scRGB output was not active")
            windows_hdr_pattern = (
                r"Windows HDR auto-detect:.*mode (?:HDR10/PQ|HDR/scRGB)"
            )
            if not re.search(windows_hdr_pattern, combined, re.IGNORECASE):
                failures.append(
                    "Windows did not report an enabled HDR output mode",
                )

    return {
        "label": label,
        "profile": profile,
        "media": str(media),
        "passed": not failures,
        "failures": failures,
        "duration_seconds": duration,
        "process_cpu": cpu,
        "exit_code": exit_code,
        "timed_out": timed_out,
        "parse_error": parse_error,
        "missing_required_log": missing_log,
        "forbidden_log_hits": forbidden_log,
        "required_hdr_output": require_hdr_output,
        "report": str(report_path),
        "log": str(log_path),
        "metrics": data,
        "command": command,
        "console_tail": output[-8000:],
    }


def parse_input(value: str) -> tuple[str, Path]:
    if "=" in value:
        label, raw_path = value.split("=", 1)
        return label, Path(raw_path).expanduser().resolve()
    path = Path(value).expanduser().resolve()
    return path.stem, path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mpv", required=True, type=Path,
                        help="path to mpv.com or mpv.exe")
    parser.add_argument("--mode", choices=("warp", "hardware", "full"),
                        default="warp")
    parser.add_argument("--input", action="append", default=[],
                        metavar="[LABEL=]PATH",
                        help="hardware sample; may be specified repeatedly")
    parser.add_argument("--frame-gen-model", type=Path,
                        help="RIFE 4.25 .fgm for the learned-path case; "
                             "defaults to ./rife425.fgm if present, else "
                             "a deterministic zero-weight CI model")
    parser.add_argument("--output", type=Path,
                        default=Path("d3d12-acceptance.json"))
    parser.add_argument("--extended", action="store_true",
                        help="test additional interpolation and tone-map "
                             "filters")
    parser.add_argument("--d3d11va-pool-check",
                        choices=("basic", "max-refs", "all"), default=None,
                        help="opt in to real H.264 D3D11VA fixed-pool checks; "
                             "max-refs requires a driver exposing 8 past and 8 "
                             "future references (default: not run)")
    parser.add_argument("--benchmark-only", action="store_true",
                        help="in full mode, skip functional cases and run "
                             "only both timed profiles")
    parser.add_argument("--no-benchmarks", action="store_true",
                        help="in full mode, skip the timed benchmark "
                             "profiles and run only the functional cases "
                             "(benchmarks are run manually)")
    parser.add_argument("--case-filter", type=str, default=None,
                        metavar="SUBSTR",
                        help="run only functional cases whose name contains "
                             "this substring (debugging)")
    parser.add_argument("--show-windows", action="store_true",
                        help="use the normal desktop. The windows take the focus "
                             "then. Benchmarks always do this")
    parser.add_argument("--jobs", type=int, default=None,
                        help="functional cases to run at the same time (default: "
                             "4 with WARP on the hidden desktop, otherwise 1)")
    parser.add_argument("--display-timing", action="store_true",
                        help="measure what only shows on the real display, which "
                             "should be idle. Never decides the result")
    parser.add_argument("--skip-cases", type=str, default="",
                        metavar="SUBSTR[,SUBSTR...]",
                        help="skip functional cases whose name contains any "
                             "comma-separated substring; recorded as skipped "
                             "in the report")
    parser.add_argument("--require-hdr-output", action="store_true",
                        help="require HDR source metadata and an active native "
                             "HDR10/scRGB swapchain in full mode")
    parser.add_argument("--timeout", type=float, default=900.0,
                        help="timeout per functional case in seconds. Only meant "
                             "to end cases that hang")
    parser.add_argument("--benchmark-seconds", type=float, default=305.0)
    parser.add_argument("--warmup-seconds", type=float, default=5.0)
    args = parser.parse_args()

    # Restart on the hidden desktop: child processes inherit it.
    benchmarks_wanted = args.mode == "full" and not args.no_benchmarks
    hidden = os.environ.get(HIDDEN_DESKTOP_ENV) == "1"
    if (sys.platform == "win32" and not hidden and not args.show_windows and
            not benchmarks_wanted):
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import hidden_desktop
        os.environ[HIDDEN_DESKTOP_ENV] = "1"
        sys.stdout.flush()
        return hidden_desktop.run([sys.executable, "-u", *sys.argv])
    if args.jobs is None:
        args.jobs = 4 if hidden and args.mode == "warp" else 1

    repo = Path(__file__).resolve().parents[1]
    mpv = args.mpv.expanduser().resolve()
    output = args.output.expanduser().resolve()
    logs = output.parent / f"{output.stem}-logs"
    logs.mkdir(parents=True, exist_ok=True)

    setup_errors = []
    if not mpv.is_file():
        setup_errors.append(f"mpv executable does not exist: {mpv}")
    setup_errors += shipped_default_errors(repo)
    setup_errors += vanilla_default_errors(mpv)
    samples: list[tuple[str, Path]] = [
        parse_input(value) for value in args.input
    ]
    if args.mode in ("hardware", "full") and not samples:
        setup_errors.append("hardware/full mode requires at least one --input")
    if args.mode == "full" and args.benchmark_seconds <= args.warmup_seconds:
        setup_errors.append("--benchmark-seconds must exceed --warmup-seconds")
    if args.benchmark_only and args.mode != "full":
        setup_errors.append("--benchmark-only requires --mode=full")
    if args.no_benchmarks and args.benchmark_only:
        setup_errors.append("--no-benchmarks conflicts with --benchmark-only")
    if args.require_hdr_output and args.mode != "full":
        setup_errors.append("--require-hdr-output requires --mode=full")
    for label, path in samples:
        if not path.is_file():
            setup_errors.append(f"sample {label!r} does not exist: {path}")

    if args.frame_gen_model:
        rife_model = args.frame_gen_model.expanduser().resolve()
        if not rife_model.is_file():
            setup_errors.append(
                f"frame generation model does not exist: {rife_model}",
            )
    else:
        rife_model = repo / "rife425.fgm"
        if not rife_model.is_file() and args.mode in ("hardware", "full"):
            try:
                rife_model = ensure_zero_rife_model(logs)
            except OSError as exc:
                setup_errors.append(
                    f"cannot create frame generation test model: {exc}",
                )
        elif not rife_model.is_file():
            # The learned case is hardware-only and will be skipped in WARP;
            # keep its command deterministic without generating 22 MB there.
            rife_model = logs / "rife425-zero.fgm"

    generated = None
    if args.mode == "warp":
        # The cases end by themselves, so this only has to be long enough for the
        # slowest machine.
        generated = logs / "deterministic-420.y4m"
        write_y4m(generated, frames=1440)
        samples = [("deterministic-420", generated)]

    static_checks = static_zero_copy_checks(repo)
    results: list[dict[str, object]] = []
    benchmarks: list[dict[str, object]] = []
    display_timing: list[dict[str, object]] = []
    if not setup_errors:
        runtime_mode = (
            "hardware" if args.mode in ("hardware", "full") else "warp"
        )
        # Run the complete feature matrix on the first sample. Additional
        # samples exercise codec/format mapping without recompiling every
        # renderer permutation.
        if not args.benchmark_only:
            feature_label, feature_media = samples[0]
            cases = feature_cases(args.extended)
            cases.append(lifecycle_case(repo, runtime_mode == "warp"))
            cases.append(ewa_resize_case(repo))
            cases.append(hdr_peak_stability_case(repo))
            cases.append(post_seek_avsync_case(repo))
            cases.extend(vrr_cases(repo))
            cases.extend(pause_refresh_cases(repo))
            cases.extend(icc_sdr_gamma_cases(logs))
            cases.extend(hdr_output_cases(logs))
            cases.extend(range_conversion_cases(repo, logs))
            if args.extended:
                cases.extend(deinterlace_cases(repo))
            if args.d3d11va_pool_check:
                cases.extend(d3d11va_pool_cases(
                    repo, args.d3d11va_pool_check))
            cases.extend(frame_gen_cases(rife_model))
            if args.display_timing:
                cases.extend(display_timing_cases(repo))
            if args.case_filter:
                cases = [
                    case for case in cases
                    if args.case_filter in case.name
                ]
                if not cases:
                    setup_errors.append(
                        f"no functional case matches --case-filter "
                        f"{args.case_filter!r}",
                    )
            skip_patterns = [
                pattern for pattern in args.skip_cases.split(",")
                if pattern.strip()
            ]
            skipped: list[dict[str, object]] = []
            if skip_patterns:
                all_names = {case.name for case in cases}
                matched = {
                    name for name in all_names
                    if any(p in name for p in skip_patterns)
                }
                unmatched = [
                    p for p in skip_patterns
                    if not any(p in name for name in all_names)
                ]
                if unmatched:
                    setup_errors.append(
                        f"--skip-cases pattern(s) match no functional case: "
                        f"{', '.join(unmatched)}",
                    )
                cases = [case for case in cases
                         if case.name not in matched]
                for name in sorted(matched):
                    skipped.append({
                        "name": name,
                        "skipped": True,
                        "passed": True,
                        "reason": "skipped via --skip-cases "
                                  "(display-state-dependent case)",
                    })
                    print(f"SKIP {name}")
            if runtime_mode != "hardware":
                for case in cases:
                    if not case.hardware_only:
                        continue
                    skipped.append({
                        "name": case.name,
                        "skipped": True,
                        "passed": True,
                        "reason": "skipped in WARP mode "
                                  "(requires the native zero-copy hwdec path)",
                    })
                    print(f"SKIP {case.name}")
                cases = [case for case in cases if not case.hardware_only]
            else:
                cases = [case for case in cases if not case.simulated_only]

            # Cases that need the zero-copy path *and* smooth playback get
            # their own light fixture: the gate samples are heavy enough that
            # frames get dropped and the ahead-of-time prepare never stays
            # populated, which is precisely the state they exist to cover.
            hwdec_sample: Path | None = None
            hwdec_reason = ""
            if runtime_mode == "hardware" and any(
                    c.name in HWDEC_SMOOTH_CASES for c in cases):
                hwdec_sample, hwdec_reason = ensure_hwdec_sample(mpv, logs)
                if not hwdec_sample:
                    for case in cases:
                        if case.name not in HWDEC_SMOOTH_CASES:
                            continue
                        skipped.append({
                            "name": case.name,
                            "skipped": True,
                            "passed": True,
                            "reason": f"no smooth hwdec fixture: "
                                      f"{hwdec_reason}",
                        })
                        print(f"SKIP {case.name}")
                    cases = [c for c in cases
                             if c.name not in HWDEC_SMOOTH_CASES]

            rife_hwdec_sample: Path | None = None
            rife_hwdec_reason = ""
            if runtime_mode == "hardware" and any(
                    c.name in HWDEC_RIFE_CASES for c in cases):
                rife_hwdec_sample, rife_hwdec_reason = \
                    ensure_rife_hwdec_sample(mpv, logs)
                if not rife_hwdec_sample:
                    for case in cases:
                        if case.name not in HWDEC_RIFE_CASES:
                            continue
                        skipped.append({
                            "name": case.name,
                            "skipped": True,
                            "passed": True,
                            "reason": f"no RIFE hwdec fixture: "
                                      f"{rife_hwdec_reason}",
                        })
                        print(f"SKIP {case.name}")
                    cases = [c for c in cases
                             if c.name not in HWDEC_RIFE_CASES]

            deinterlace_sample: Path | None = None
            if runtime_mode == "hardware" and any(
                    c.name in HWDEC_DEINTERLACE_CASES for c in cases):
                deinterlace_sample, reason = encode_hwdec_sample(
                    mpv, logs / "hwdec-deinterlace-25fps.mp4", 640, 360, 25, 250)
                if not deinterlace_sample:
                    setup_errors.append(f"deinterlacing fixture could not be encoded: {reason}")
                    cases = [c for c in cases if c.name not in HWDEC_DEINTERLACE_CASES]

            d3d11va_sample: Path | None = None
            if runtime_mode == "hardware" and any(
                    c.name in D3D11VA_POOL_CASES for c in cases):
                d3d11va_sample, reason = encode_hwdec_sample(
                    mpv, logs / "hwdec-d3d11va-pool-25fps.mp4",
                    640, 360, 25, 250,
                    encoder_choices=(
                        ("libx264", "preset=ultrafast,crf=28,g=30"),
                        ("h264_mf", "g=30"),
                    ))
                if not d3d11va_sample:
                    setup_errors.append(
                        f"D3D11VA H.264 fixture could not be encoded: {reason}")
                    cases = [c for c in cases
                             if c.name not in D3D11VA_POOL_CASES]

            def prepare(case: TestCase) -> tuple[Path, Path]:
                media = feature_media
                if case.name in HWDEC_SMOOTH_CASES and hwdec_sample:
                    media = hwdec_sample
                if case.name in HWDEC_RIFE_CASES and rife_hwdec_sample:
                    media = rife_hwdec_sample
                if case.name in HWDEC_DEINTERLACE_CASES and deinterlace_sample:
                    media = deinterlace_sample
                if case.name in D3D11VA_POOL_CASES and d3d11va_sample:
                    media = d3d11va_sample
                return media, logs / f"{slug(feature_label)}-{case.name}.log"

            def run_functional(case: TestCase) -> dict[str, object]:
                media, log = prepare(case)
                result = run_case(mpv, media, case, runtime_mode, log,
                                  args.timeout, repo)
                # An environment skip is not a pass: say skip, and rely on
                # run_case's own line for the reason.
                verdict = ("SKIP" if result.get("skipped") else
                           "PASS" if result["passed"] else "FAIL")
                print(f"{verdict} {case.name}")
                return result

            measurements = [case for case in cases if case.measurement]
            with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
                results += pool.map(run_functional, [
                    case for case in cases if not case.measurement])
            # Nothing else may run next to these.
            for case in measurements:
                if case.needs_screen and hidden:
                    print(f"TIMING inconclusive {case.name}\n    needs "
                          f"--show-windows")
                    display_timing.append({
                        "name": case.name,
                        "verdict": "inconclusive",
                        "reasons": ["the windows were not on the screen"],
                    })
                    continue
                media, log = prepare(case)
                display_timing.append(measure_display_timing(
                    mpv, media, case, runtime_mode, log, args.timeout, repo))
            results = skipped + results

            for label, media in samples[1:]:
                case = smoke_case(label)
                log = logs / f"{case.name}.log"
                result = run_case(mpv, media, case, runtime_mode, log,
                                  args.timeout, repo)
                results.append(result)
                print(f"{'PASS' if result['passed'] else 'FAIL'} {case.name}")

            if runtime_mode == "hardware" and len(samples) > 1:
                playlist = logs / "codec-resolution-pixfmt-transitions.m3u"
                write_playlist(playlist, samples)
                case = transition_case(repo, len(samples))
                log = logs / f"{case.name}.log"
                result = run_case(mpv, playlist, case, runtime_mode, log,
                                  args.timeout, repo)
                results.append(result)
                print(f"{'PASS' if result['passed'] else 'FAIL'} {case.name}")

        if args.mode == "full" and not args.no_benchmarks:
            benchmark_timeout = max(
                args.timeout,
                args.benchmark_seconds + 2 * args.warmup_seconds + 60,
            )
            for label, media in samples:
                for profile in ("baseline", "quality"):
                    result = run_benchmark(
                        mpv, media, label, profile, logs, repo,
                        args.benchmark_seconds, args.warmup_seconds,
                        benchmark_timeout, args.require_hdr_output,
                    )
                    benchmarks.append(result)
                    print(f"{'PASS' if result['passed'] else 'FAIL'} "
                          f"benchmark-{label}-{profile}")
                # Measure the very first seconds of playback, without the
                # warmup window that the regular profiles discard.
                result = run_benchmark(
                    mpv, media, label, "startup", logs, repo,
                    2.0, 0.0, benchmark_timeout, args.require_hdr_output,
                )
                benchmarks.append(result)
                print(f"{'PASS' if result['passed'] else 'FAIL'} "
                      f"benchmark-{label}-startup")

    passed = (not setup_errors and bool(static_checks.get("passed")) and
              all(bool(result["passed"]) for result in results) and
              all(bool(result["passed"]) for result in benchmarks))
    report = {
        "schema": SCHEMA_VERSION,
        "passed": passed,
        "mode": args.mode,
        "extended": args.extended,
        "benchmark_only": args.benchmark_only,
        "no_benchmarks": args.no_benchmarks,
        "frame_gen_model": str(rife_model),
        "require_hdr_output": args.require_hdr_output,
        "mpv": str(mpv),
        "generated_input": str(generated) if generated else None,
        "windows_shown": not hidden,
        "setup_errors": setup_errors,
        "static_zero_copy_checks": static_checks,
        "functional_cases": results,
        "benchmarks": benchmarks,
        # Not part of "passed", see display_timing_cases().
        "display_timing": display_timing,
    }
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n",
                      encoding="utf-8")
    for error in setup_errors:
        print(f"ERROR {error}")
    print(f"Wrote {output}")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
