#!/usr/bin/env python3
"""Compare local mpv/FFmpeg feature support against a reference build dump.

The reference is a set of plain-text dumps produced from shinchiro's Windows
releases (see TOOLS/ref/shinchiro-20260610/). Local feature data is read from
the Meson build directory:

* build/subprojects/ffmpeg/config_components.h and config.h (FFmpeg port)
* build/config.h (mpv)
* live output of build/mpv.com --gpu-context=help, --vo=help, ... etc.

Usage::

    python TOOLS/feature-parity.py [--build-dir build]
        [--ref-dir TOOLS/ref/shinchiro-20260610]
        [--mpv build/mpv.com]
        [--output build/feature-parity.json|.md]
        [--check] [--allowlist TOOLS/ref/feature-parity-allowlist.json]

``--check`` exits 1 when a gap is not listed in the allowlist; this is the
release gate. The allowlist is the list of *known, accepted* gaps and shrinks
as parity work lands.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent

# ---------------------------------------------------------------------------
# FFmpeg component name normalization
# ---------------------------------------------------------------------------

# CLI names (ffmpeg -decoders etc. / -demuxers) -> internal config name.
# The Meson port uses the internal configure names (CONFIG_<name>_<SUFFIX>).
# Some renames are category-specific (e.g. g722 is the demuxer name, while the
# decoder was renamed adpcm_g722 in the 2026 FFmpeg 8.x line).
CODEC_ALIASES = {
    "012v": "zero12v",
    "4xm": "fourxm",
    "8bps": "eightbps",
    "8svx_exp": "eightsvx_exp",
    "8svx_fib": "eightsvx_fib",
    "acelp.kelvin": "acelp_kelvin",
    "atrac3plus": "atrac3p",
    "atrac3plusal": "atrac3pal",
    "binkvideo": "bink",
    "camstudio": "cscd",
    "camtasia": "tscc",
    "cc_dec": "ccaption",
    "g722": "adpcm_g722",
    "g726": "adpcm_g726",
    "g726le": "adpcm_g726le",
    "hnm4video": "hnm4_video",
    "idcinvideo": "idcin",
    "iff": "iff_ilbm",
    "interplayacm": "interplay_acm",
    "interplayvideo": "interplay_video",
    "libaom-av1": "libaom_av1",
    "libvpx-vp9": "libvpx_vp9",
    "mov_text": "movtext",
    "msmpeg4": "msmpeg4v3",
    "real_144": "ra_144",
    "real_288": "ra_288",
    "roqvideo": "roq",
    "smackvid": "smacker",
    "ultimotion": "ulti",
    "vqavideo": "vqa",
    "wavesynth": "ffwavesynth",
}

DEMUXER_ALIASES = {
    "3dostr": "threedostr",
    "4xm": "fourxm",
    "alaw": "pcm_alaw",
    "alias_pix": "image2_alias_pix",
    "brender_pix": "image2_brender_pix",
    "dvd": "mpeg2dvd",
    "f32be": "pcm_f32be",
    "f32le": "pcm_f32le",
    "f64be": "pcm_f64be",
    "f64le": "pcm_f64le",
    "matroska,webm": "matroska",
    "mov,mp4,m4a,3gp,3g2,mj2": "mov",
    "mpeg": "mpegps",
    "msnwctcp": "msnwc_tcp",
    "mulaw": "pcm_mulaw",
    "s16be": "pcm_s16be",
    "s16le": "pcm_s16le",
    "s24be": "pcm_s24be",
    "s24le": "pcm_s24le",
    "s32be": "pcm_s32be",
    "s32le": "pcm_s32le",
    "s8": "pcm_s8",
    "shn": "shorten",
    "smk": "smacker",
    "u16be": "pcm_u16be",
    "u16le": "pcm_u16le",
    "u24be": "pcm_u24be",
    "u24le": "pcm_u24le",
    "u32be": "pcm_u32be",
    "u32le": "pcm_u32le",
    "u8": "pcm_u8",
    "vc1test": "vc1t",
    "vidc": "pcm_vidc",
    "wc3movie": "wc3",
}

MUXER_ALIASES = {
    "3g2": "tg2",
    "3gp": "tgp",
    "4xm": "fourxm",
    "alaw": "pcm_alaw",
    "dvd": "mpeg2dvd",
    "f32be": "pcm_f32be",
    "f32le": "pcm_f32le",
    "f64be": "pcm_f64be",
    "f64le": "pcm_f64le",
    "mpeg": "mpeg1system",
    "mulaw": "pcm_mulaw",
    "s16be": "pcm_s16be",
    "s16le": "pcm_s16le",
    "s24be": "pcm_s24be",
    "s24le": "pcm_s24le",
    "s32be": "pcm_s32be",
    "s32le": "pcm_s32le",
    "s8": "pcm_s8",
    "stream_segment,ssegment": "stream_segment",
    "svcd": "mpeg2svcd",
    "u16be": "pcm_u16be",
    "u16le": "pcm_u16le",
    "u24be": "pcm_u24be",
    "u24le": "pcm_u24le",
    "u32be": "pcm_u32be",
    "u32le": "pcm_u32le",
    "u8": "pcm_u8",
    "vc1test": "vc1t",
    "vcd": "mpeg1vcd",
    "vidc": "pcm_vidc",
    "vob": "mpeg2vob",
}

FILTER_ALIASES = {
    "abuffer": "asrc_abuffer",
    "abuffersink": "asink_abuffer",
    "buffer": "vsrc_buffer",
    "buffersink": "vsink_buffer",
}

BSF_ALIASES = {
    "dump_extra": "dump_extradata",
    "imxdump": "imx_dump_header",
    "mjpegadump": "mjpega_dump_header",
    "remove_extra": "remove_extradata",
}

PROTOCOL_ALIASES = {
    "ipfs": "ipfs_gateway",
    "ipns": "ipns_gateway",
    # FFmpeg's config name for the protocol registered as "srt" is
    # CONFIG_LIBSRT_PROTOCOL.
    "libsrt": "srt",
}

CATEGORY_ALIASES = {
    "decoders": CODEC_ALIASES,
    "encoders": CODEC_ALIASES,
    "demuxers": DEMUXER_ALIASES,
    "muxers": MUXER_ALIASES,
    "filters": FILTER_ALIASES,
    "bsfs": BSF_ALIASES,
    "protocols": PROTOCOL_ALIASES,
}

# image_*_pipe demuxers: CLI omits the image_ prefix.
IMAGE_PIPE_RE = re.compile(r"^([a-z0-9_]+)_pipe$")


def normalize_component(name: str, category: str | None = None) -> str:
    name = name.lower()
    if category:
        name = CATEGORY_ALIASES.get(category, {}).get(name, name)
    m = IMAGE_PIPE_RE.match(name)
    if m:
        return f"image_{name}"
    return name


FLAG_NAME_RE = re.compile(r"^[vasdtfexb.]$")
FLAGS_RE = re.compile(r"^([VASDTFEXB.]{1,7})\s+(\S+)")


def parse_ref_ffmpeg_list(path: Path, category: str | None = None) -> set[str]:
    """Parse one `ffmpeg -X` reference dump into a set of names."""
    text = path.read_text(encoding="utf-8-sig", errors="replace")
    out: set[str] = set()
    for line in text.splitlines():
        line = line.strip()
        if (
            not line
            or line.startswith("Exiting")
            or "=" in line
            or re.fullmatch(r"-+", line)
        ):
            continue
        if line.endswith(":"):
            continue
        m = FLAGS_RE.match(line)
        if m:
            name = m.group(2).split("(")[0]
        else:
            name = line.split()[0].split("(")[0]
        name = normalize_component(name, category)
        out.add(name)
    # Drop single-character flag tokens (e.g. "d" from " D d dshow").
    return {n for n in out if not FLAG_NAME_RE.match(n)}


CATEGORY_SUFFIXES = {
    "decoders": "DECODER",
    "encoders": "ENCODER",
    "demuxers": "DEMUXER",
    "muxers": "MUXER",
    "parsers": "PARSER",
    "bsfs": "BSF",
    "protocols": "PROTOCOL",
    "filters": "FILTER",
    "hwaccels": "HWACCEL",
    "indevs": "INDEV",
    "outdevs": "OUTDEV",
}


def parse_local_components(config_components: Path) -> dict[str, set[str]]:
    text = config_components.read_text(encoding="utf-8", errors="replace")
    result: dict[str, set[str]] = {}
    for category, suffix in CATEGORY_SUFFIXES.items():
        pattern = re.compile(rf"#define\s+CONFIG_([A-Z0-9_]+)_{suffix}\s+1\b")
        result[category] = {
            normalize_component(m.group(1).lower(), category)
            for m in pattern.finditer(text)
        }
    return result


def parse_ref_ffmpeg_dir(ref_dir: Path) -> dict[str, set[str]]:
    result: dict[str, set[str]] = {}
    for category, filename in (
        ("decoders", "ffmpeg-decoders.txt"),
        ("encoders", "ffmpeg-encoders.txt"),
        ("demuxers", "ffmpeg-demuxers.txt"),
        ("muxers", "ffmpeg-muxers.txt"),
        ("protocols", "ffmpeg-protocols.txt"),
        ("filters", "ffmpeg-filters.txt"),
        ("bsfs", "ffmpeg-bsfs.txt"),
        ("hwaccels", "ffmpeg-hwaccels.txt"),
        ("devices", "ffmpeg-devices.txt"),
    ):
        path = ref_dir / filename
        if path.is_file():
            result[category] = parse_ref_ffmpeg_list(path, category)
    return result


def parse_ref_buildconf(ref_dir: Path) -> set[str]:
    path = ref_dir / "ffmpeg-buildconf.txt"
    if not path.is_file():
        return set()
    text = path.read_text(encoding="utf-8-sig", errors="replace")
    flags: set[str] = set()
    for line in text.splitlines():
        line = line.strip()
        m = re.match(r"^--(enable|disable)-([a-z0-9_]+)(?:=([^ ]+))?", line)
        if m:
            flags.add(f"{m.group(1)}:{m.group(2)}")
    return flags


def parse_local_ffmpeg_features(config_h: Path) -> dict[str, int]:
    text = config_h.read_text(encoding="utf-8", errors="replace")
    features: dict[str, int] = {}
    for m in re.finditer(r"#define\s+(CONFIG_[A-Z0-9_]+)\s+(\d+)", text):
        features[m.group(1).lower()] = int(m.group(2))
    return features


def parse_local_mpv_features(config_h: Path) -> dict[str, int]:
    text = config_h.read_text(encoding="utf-8", errors="replace")
    features: dict[str, int] = {}
    for m in re.finditer(r"#define\s+(HAVE_[A-Z0-9_]+)\s+(\d+)", text):
        features[m.group(1).lower()] = int(m.group(2))
    return features


def parse_mpv_list(text: str, header: str, end_headers: tuple[str, ...] = ()) -> set[str]:
    """Parse an 'Available X:' / 'Valid values...' block from mpv help."""
    lines = text.splitlines()
    start = None
    for i, line in enumerate(lines):
        if header in line:
            start = i + 1
            break
    if start is None:
        return set()
    names: set[str] = set()
    for line in lines[start:]:
        stripped = line.strip()
        if not stripped:
            continue
        if any(end in stripped for end in end_headers):
            break
        if stripped.endswith(":"):
            continue
        parts = stripped.split(None, 1)
        if len(parts) == 1:
            names.add(parts[0])
        else:
            names.add(parts[0])
    return names


def mpv_help_output(mpv: Path, option: str) -> str:
    proc = subprocess.run(
        [str(mpv), f"--{option}=help"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    return proc.stdout + proc.stderr


def collect_local(mpv: Path, build_dir: Path) -> dict:
    ffmpeg_components = parse_local_components(
        build_dir / "subprojects/ffmpeg/config_components.h"
    )
    ffmpeg_features = parse_local_ffmpeg_features(
        build_dir / "subprojects/ffmpeg/config.h"
    )
    mpv_features = parse_local_mpv_features(build_dir / "config.h")

    mpv_lists: dict[str, set[str]] = {}
    mpv_lists["gpu-context"] = parse_mpv_list(
        mpv_help_output(mpv, "gpu-context"), "Available GPU contexts:"
    )
    mpv_lists["gpu-api"] = parse_mpv_list(
        mpv_help_output(mpv, "gpu-api"),
        "Available GPU APIs:",
        ("Available GPU APIs and contexts:",),
    )
    mpv_lists["vo"] = parse_mpv_list(mpv_help_output(mpv, "vo"), "Available video outputs:")
    mpv_lists["ao"] = parse_mpv_list(mpv_help_output(mpv, "ao"), "Available audio outputs:")
    mpv_lists["demuxer"] = parse_mpv_list(mpv_help_output(mpv, "demuxer"), "Available demuxers:")
    mpv_lists["hwdec"] = parse_mpv_list(
        mpv_help_output(mpv, "hwdec"), "Valid values (with alternative full names):"
    )
    mpv_lists["spirv-compiler"] = parse_mpv_list(
        mpv_help_output(mpv, "spirv-compiler"),
        "Valid values for option spirv-compiler are:",
    )
    vf = mpv_help_output(mpv, "vf")
    mpv_lists["vf"] = parse_mpv_list(vf, "Available video filters:", ("Available libavfilter",))
    af = mpv_help_output(mpv, "af")
    mpv_lists["af"] = parse_mpv_list(af, "Available audio filters:", ("Available libavfilter",))
    return {
        "ffmpeg_components": ffmpeg_components,
        "ffmpeg_features": ffmpeg_features,
        "mpv_features": mpv_features,
        "mpv_lists": mpv_lists,
    }


def collect_reference(ref_dir: Path) -> dict:
    ffmpeg_components = parse_ref_ffmpeg_dir(ref_dir)
    mpv: dict[str, set[str]] = {}
    for name, key in (
        ("gpu-context", "gpu-context"),
        ("gpu-api", "gpu-api"),
        ("vo", "vo"),
        ("ao", "ao"),
        ("demuxer", "demuxer"),
        ("hwdec", "hwdec"),
        ("spirv", "spirv-compiler"),
        ("vf", "vf"),
        ("af", "af"),
    ):
        path = ref_dir / f"mpv-{name}.txt"
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8-sig", errors="replace")
        if key in ("gpu-context", "gpu-api", "vo", "ao", "demuxer", "vf", "af"):
            if key == "gpu-context":
                mpv[key] = parse_mpv_list(text, "Available GPU contexts:")
            elif key == "gpu-api":
                mpv[key] = parse_mpv_list(
                    text, "Available GPU APIs:", ("Available GPU APIs and contexts:",)
                )
            elif key == "vo":
                mpv[key] = parse_mpv_list(text, "Available video outputs:")
            elif key == "ao":
                mpv[key] = parse_mpv_list(text, "Available audio outputs:")
            elif key == "demuxer":
                mpv[key] = parse_mpv_list(text, "Available demuxers:")
            elif key == "vf":
                mpv[key] = parse_mpv_list(
                    text, "Available video filters:", ("Available libavfilter",)
                )
            else:
                mpv[key] = parse_mpv_list(
                    text, "Available audio filters:", ("Available libavfilter",)
                )
        elif key == "hwdec":
            mpv[key] = parse_mpv_list(
                text, "Valid values (with alternative full names):"
            )
        else:
            mpv[key] = parse_mpv_list(
                text, "Valid values for option spirv-compiler are:"
            )
    return {
        "ffmpeg_components": ffmpeg_components,
        "ffmpeg_buildconf": parse_ref_buildconf(ref_dir),
        "mpv_lists": mpv,
    }


def diff_sets(local: set[str], reference: set[str]) -> tuple[list[str], list[str]]:
    missing = sorted(reference - local)
    extra = sorted(local - reference)
    return missing, extra


def build_report(local: dict, reference: dict) -> dict:
    report: dict = {"ffmpeg_components": {}, "mpv_lists": {}}
    for category in CATEGORY_SUFFIXES:
        l = local["ffmpeg_components"].get(category, set())
        r = reference["ffmpeg_components"].get(category, set())
        if category == "hwaccels":
            # The reference dump lists hwaccel *families* (d3d11va, cuda, ...)
            # while the local config has per-codec entries (h264_d3d11va, ...).
            l = {n.split("_", 1)[1] if "_" in n else n for n in l}
        missing, extra = diff_sets(l, r)
        report["ffmpeg_components"][category] = {
            "local": len(l),
            "reference": len(r),
            "missing": missing,
            "extra": extra,
        }
    for name in sorted(set(local["mpv_lists"]) | set(reference["mpv_lists"])):
        l = local["mpv_lists"].get(name, set())
        r = reference["mpv_lists"].get(name, set())
        missing, extra = diff_sets(l, r)
        report["mpv_lists"][name] = {
            "local": len(l),
            "reference": len(r),
            "missing": missing,
            "extra": extra,
        }
    return report


def all_gaps(report: dict) -> dict[str, list[str]]:
    gaps: dict[str, list[str]] = {}
    for category, data in report["ffmpeg_components"].items():
        if data["missing"]:
            gaps[f"ffmpeg:{category}"] = data["missing"]
    for name, data in report["mpv_lists"].items():
        if data["missing"]:
            gaps[f"mpv:{name}"] = data["missing"]
    return gaps


def load_allowlist(path: Path) -> dict[str, list[str]]:
    if not path.is_file():
        return {}
    return json.loads(path.read_text(encoding="utf-8"))


def check_gaps(gaps: dict[str, list[str]], allowlist: dict[str, list[str]]) -> list[str]:
    violations: list[str] = []
    for key, names in gaps.items():
        tolerated = set(allowlist.get(key, []))
        for name in names:
            if name not in tolerated:
                violations.append(f"{key}: {name}")
    return violations


def render_markdown(report: dict) -> str:
    lines = ["# Feature parity report", ""]
    lines.append("## FFmpeg components")
    lines.append("")
    lines.append("| Category | Local | Reference | Missing | Extra |")
    lines.append("| --- | --- | --- | --- | --- |")
    for category, data in report["ffmpeg_components"].items():
        lines.append(
            f"| {category} | {data['local']} | {data['reference']} | "
            f"{', '.join(data['missing'][:8])}{'…' if len(data['missing']) > 8 else ''} | "
            f"{', '.join(data['extra'][:4])}{'…' if len(data['extra']) > 4 else ''} |"
        )
    lines.append("")
    lines.append("## mpv feature lists")
    lines.append("")
    lines.append("| List | Local | Reference | Missing | Extra |")
    lines.append("| --- | --- | --- | --- | --- |")
    for name, data in report["mpv_lists"].items():
        lines.append(
            f"| {name} | {data['local']} | {data['reference']} | "
            f"{', '.join(data['missing'][:8])}{'…' if len(data['missing']) > 8 else ''} | "
            f"{', '.join(data['extra'][:4])}{'…' if len(data['extra']) > 4 else ''} |"
        )
    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument(
        "--ref-dir", type=Path, default=ROOT / "TOOLS/ref/shinchiro-20260610"
    )
    parser.add_argument("--mpv", type=Path, default=None)
    parser.add_argument("--output", type=Path, default=None)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--allowlist", type=Path, default=None)
    args = parser.parse_args()

    build_dir = args.build_dir.resolve()
    ref_dir = args.ref_dir.resolve()
    mpv = args.mpv.resolve() if args.mpv else build_dir / "mpv.com"

    local = collect_local(mpv, build_dir)
    reference = collect_reference(ref_dir)
    report = build_report(local, reference)

    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        if args.output.suffix == ".md":
            args.output.write_text(render_markdown(report), encoding="utf-8")
        else:
            args.output.write_text(
                json.dumps(report, indent=1, ensure_ascii=False), encoding="utf-8"
            )
        print(f"wrote {args.output}")

    gaps = all_gaps(report)

    if args.check:
        allowlist = load_allowlist(
            args.allowlist if args.allowlist else ROOT / "TOOLS/ref/feature-parity-allowlist.json"
        )
        violations = check_gaps(gaps, allowlist)
        if violations:
            print("feature parity gate FAILED:", file=sys.stderr)
            for violation in violations:
                print(f"  {violation}", file=sys.stderr)
            return 1
        print("feature parity gate passed")
    else:
        for key, names in sorted(gaps.items()):
            print(f"{key}: {len(names)} missing")
            for name in names:
                print(f"  - {name}")
        if not gaps:
            print("no gaps: local feature set covers the reference")
    return 0


if __name__ == "__main__":
    sys.exit(main())
