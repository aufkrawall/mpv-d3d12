#!/usr/bin/env python3
"""Export RIFE 4.25 to ONNX and benchmark ONNX Runtime DirectML.

This is an isolated research tool.  It deliberately imports ONNX Runtime only
when validation or benchmarking is requested, so the normal mpv build has no
ORT dependency.  Put unpacked wheels on PYTHONPATH instead of installing them.
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
import time
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fg.blob import read as read_fgm  # noqa: E402


SCALES = (16.0, 8.0, 4.0, 2.0, 1.0)


def base_grid(height: int, width: int) -> np.ndarray:
    x = np.linspace(-1.0, 1.0, width, dtype=np.float32)
    y = np.linspace(-1.0, 1.0, height, dtype=np.float32)
    gx, gy = np.meshgrid(x, y)
    return np.stack((gx, gy), axis=-1)[None]


class Rife425(nn.Module):
    """Functional PyTorch transcription of TOOLS/fg/ifnet.py.

    The .fgm weights are OHWI.  PyTorch Conv2d consumes OIHW and ConvTranspose
    consumes IOHW, so the two accessors intentionally use different
    permutations.
    """

    def __init__(self, weights: dict[str, np.ndarray]):
        super().__init__()
        self._names: dict[str, str] = {}
        for index, (name, value) in enumerate(sorted(weights.items())):
            safe = f"w_{index:03d}"
            self.register_buffer(safe, torch.from_numpy(value.copy()))
            self._names[name] = safe

    def weight(self, name: str) -> torch.Tensor:
        return getattr(self, self._names[name])

    def conv(self, prefix: str, value: torch.Tensor,
             stride: int = 1, pad: int = 1) -> torch.Tensor:
        weight = self.weight(prefix + ".weight").permute(0, 3, 1, 2)
        bias = self.weight(prefix + ".bias")
        return F.conv2d(value, weight, bias, stride=stride, padding=pad)

    def conv_transpose(self, prefix: str, value: torch.Tensor) -> torch.Tensor:
        weight = self.weight(prefix + ".weight").permute(3, 0, 1, 2)
        bias = self.weight(prefix + ".bias")
        return F.conv_transpose2d(value, weight, bias, stride=2, padding=1)

    @staticmethod
    def lrelu(value: torch.Tensor) -> torch.Tensor:
        return F.leaky_relu(value, negative_slope=0.2)

    def encode(self, image: torch.Tensor) -> torch.Tensor:
        value = self.lrelu(self.conv("encode.cnn0", image, stride=2))
        value = self.lrelu(self.conv("encode.cnn1", value))
        value = self.lrelu(self.conv("encode.cnn2", value))
        return self.conv_transpose("encode.cnn3", value)

    @staticmethod
    def resize(value: torch.Tensor, scale: float) -> torch.Tensor:
        if scale == 1.0:
            return value
        return F.interpolate(value, scale_factor=scale, mode="bilinear",
                             align_corners=False,
                             recompute_scale_factor=False)

    @staticmethod
    def warp(image: torch.Tensor, flow: torch.Tensor,
             grid: torch.Tensor) -> torch.Tensor:
        height, width = image.shape[-2:]
        scale = torch.tensor([2.0 / (width - 1.0),
                              2.0 / (height - 1.0)],
                             dtype=image.dtype, device=image.device)
        offset = flow[:, :2].permute(0, 2, 3, 1) * scale
        return F.grid_sample(image, grid + offset, mode="bilinear",
                             padding_mode="border", align_corners=True)

    def block(self, index: int, value: torch.Tensor,
              flow: torch.Tensor | None, scale: float):
        prefix = f"block{index}"
        value = self.resize(value, 1.0 / scale)
        if flow is not None:
            small_flow = self.resize(flow, 1.0 / scale) / scale
            value = torch.cat((value, small_flow), dim=1)

        feat = self.lrelu(self.conv(prefix + ".conv0.0.conv", value,
                                    stride=2))
        feat = self.lrelu(self.conv(prefix + ".conv0.1.conv", feat,
                                    stride=2))
        for layer in range(8):
            conv_prefix = f"{prefix}.convblock.{layer}"
            beta = self.weight(conv_prefix + ".beta").reshape(1, -1, 1, 1)
            feat = self.lrelu(self.conv(conv_prefix + ".conv", feat) * beta +
                              feat)

        value = self.conv_transpose(prefix + ".lastconv", feat)
        value = F.pixel_shuffle(value, 2)
        value = self.resize(value, scale)
        return value[:, :4] * scale, value[:, 4:5], value[:, 5:]

    def forward(self, img0: torch.Tensor, img1: torch.Tensor,
                timestep: torch.Tensor, grid: torch.Tensor) -> torch.Tensor:
        f0 = self.encode(img0)
        f1 = self.encode(img1)
        flow = None
        mask = None
        feat = None
        warped0, warped1 = img0, img1

        for index, scale in enumerate(SCALES):
            if flow is None:
                value = torch.cat((img0, img1, f0, f1, timestep), dim=1)
                flow, mask, feat = self.block(index, value, None, scale)
            else:
                wf0 = self.warp(f0, flow[:, :2], grid)
                wf1 = self.warp(f1, flow[:, 2:4], grid)
                value = torch.cat((warped0, warped1, wf0, wf1, timestep,
                                   mask, feat), dim=1)
                delta, mask, feat = self.block(index, value, flow, scale)
                flow = flow + delta
            warped0 = self.warp(img0, flow[:, :2], grid)
            warped1 = self.warp(img1, flow[:, 2:4], grid)

        blend = torch.sigmoid(mask)
        return warped0 * blend + warped1 * (1.0 - blend)


def export_model(model_path: Path, output: Path, width: int,
                 height: int, opset: int) -> dict:
    _, weights = read_fgm(model_path)
    model = Rife425(weights).eval()
    zeros3 = torch.zeros((1, 3, height, width), dtype=torch.float32)
    timestep = torch.full((1, 1, height, width), 0.5,
                          dtype=torch.float32)
    grid = torch.from_numpy(base_grid(height, width))

    output.parent.mkdir(parents=True, exist_ok=True)
    start = time.perf_counter()
    with torch.inference_mode():
        torch.onnx.export(
            model, (zeros3, zeros3, timestep, grid), str(output),
            input_names=("img0", "img1", "timestep", "base_grid"),
            output_names=("output",), opset_version=opset,
            do_constant_folding=True, dynamo=False,
        )
    elapsed = time.perf_counter() - start

    import onnx
    graph = onnx.load(str(output), load_external_data=False)
    onnx.checker.check_model(graph)
    ops: dict[str, int] = {}
    for node in graph.graph.node:
        ops[node.op_type] = ops.get(node.op_type, 0) + 1
    return {
        "path": str(output),
        "bytes": output.stat().st_size,
        "export_seconds": elapsed,
        "nodes": len(graph.graph.node),
        "operators": dict(sorted(ops.items())),
        "opset": opset,
        "shape": [1, 3, height, width],
    }


def load_fixture(path: Path):
    raw = path.read_bytes()
    magic, width, height, timestep, scale, flow_div = struct.unpack_from(
        "<8sIIffI", raw, 0)
    if magic != b"FGFIX002" or scale != 1.0 or flow_div != 1:
        raise ValueError("fixture must be FGFIX002 at native scale/divisor")
    count = width * height * 3
    values = np.frombuffer(raw, dtype="<f4", offset=28,
                           count=count * 3).reshape(3, height, width, 3)
    images = [np.ascontiguousarray(values[i].transpose(2, 0, 1)[None])
              for i in range(3)]
    ts = np.full((1, 1, height, width), timestep, dtype=np.float32)
    return width, height, images[0], images[1], ts, images[2]


def create_session(path: Path, provider: str, profile: bool = False):
    import onnxruntime as ort
    providers = {
        "dml": ["DmlExecutionProvider"],
        "cpu": ["CPUExecutionProvider"],
    }[provider]
    options = ort.SessionOptions()
    options.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
    options.enable_profiling = profile
    start = time.perf_counter()
    session = ort.InferenceSession(str(path), sess_options=options,
                                   providers=providers)
    return session, (time.perf_counter() - start) * 1000.0


def validate_model(onnx_path: Path, fixture_path: Path,
                   provider: str) -> dict:
    width, height, img0, img1, timestep, expected = load_fixture(fixture_path)
    session, init_ms = create_session(onnx_path, provider, profile=True)
    grid = base_grid(height, width)
    start = time.perf_counter()
    output = session.run(["output"], {
        "img0": img0,
        "img1": img1,
        "timestep": timestep,
        "base_grid": grid,
    })[0]
    run_ms = (time.perf_counter() - start) * 1000.0
    profile_path = Path(session.end_profiling())
    events = json.loads(profile_path.read_text(encoding="utf-8"))
    providers = sorted({
        event.get("args", {}).get("provider")
        for event in events
        if event.get("args", {}).get("provider")
    })
    actual = output[0].transpose(1, 2, 0)
    reference = expected[0].transpose(1, 2, 0)
    diff = np.abs(actual - reference)
    return {
        "provider": provider,
        "session_providers": session.get_providers(),
        "profile_providers": providers,
        "init_ms": init_ms,
        "first_run_ms": run_ms,
        "max_abs_diff": float(diff.max()),
        "mean_abs_diff": float(diff.mean()),
        "passed": bool(diff.max() <= 1e-3),
        "profile": str(profile_path),
    }


def percentile(values: np.ndarray, value: float) -> float:
    return float(np.percentile(values, value, method="linear"))


def benchmark_model(onnx_path: Path, width: int, height: int,
                    provider: str, warmup: int, runs: int,
                    repetitions: int) -> dict:
    import onnxruntime as ort
    rng = np.random.default_rng(425)
    img0 = rng.random((1, 3, height, width), dtype=np.float32)
    img1 = rng.random((1, 3, height, width), dtype=np.float32)
    timestep = np.full((1, 1, height, width), 0.5, dtype=np.float32)
    grid = base_grid(height, width)
    session, init_ms = create_session(onnx_path, provider)

    if provider == "dml":
        device_inputs = {
            name: ort.OrtValue.ortvalue_from_numpy(value, "dml", 0)
            for name, value in (("img0", img0), ("img1", img1),
                                ("timestep", timestep), ("base_grid", grid))
        }
        output = ort.OrtValue.ortvalue_from_shape_and_type(
            [1, 3, height, width], np.float32, "dml", 0)
        binding = session.io_binding()
        for name, value in device_inputs.items():
            binding.bind_ortvalue_input(name, value)
        binding.bind_ortvalue_output("output", output)

        def run_once():
            session.run_with_iobinding(binding)
            binding.synchronize_outputs()
    else:
        inputs = {"img0": img0, "img1": img1, "timestep": timestep,
                  "base_grid": grid}

        def run_once():
            session.run(["output"], inputs)

    repeats = []
    all_samples = []
    for repetition in range(repetitions):
        for _ in range(warmup):
            run_once()
        samples = np.empty(runs, dtype=np.float64)
        for index in range(runs):
            start = time.perf_counter_ns()
            run_once()
            samples[index] = (time.perf_counter_ns() - start) / 1e6
        all_samples.append(samples)
        repeats.append({
            "repetition": repetition + 1,
            "best_ms": float(samples.min()),
            "median_ms": percentile(samples, 50),
            "p95_ms": percentile(samples, 95),
            "p99_ms": percentile(samples, 99),
            "mean_ms": float(samples.mean()),
        })

    samples = np.concatenate(all_samples)
    tensor_bytes = img0.nbytes + img1.nbytes + timestep.nbytes + grid.nbytes + \
                   3 * height * width * 4
    return {
        "provider": provider,
        "session_providers": session.get_providers(),
        "shape": [1, 3, height, width],
        "warmup": warmup,
        "runs": runs,
        "repetitions": repetitions,
        "init_ms": init_ms,
        "bound_io_mib": tensor_bytes / (1024 * 1024),
        "repeats": repeats,
        "aggregate": {
            "samples": int(samples.size),
            "best_ms": float(samples.min()),
            "median_ms": percentile(samples, 50),
            "p95_ms": percentile(samples, 95),
            "p99_ms": percentile(samples, 99),
            "mean_ms": float(samples.mean()),
        },
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", type=Path, required=True)
    parser.add_argument("--onnx", type=Path, required=True)
    parser.add_argument("--width", type=int, default=64)
    parser.add_argument("--height", type=int, default=64)
    parser.add_argument("--opset", type=int, default=17)
    parser.add_argument("--export", action="store_true")
    parser.add_argument("--fixture", type=Path)
    parser.add_argument("--provider", choices=("dml", "cpu"), default="dml")
    parser.add_argument("--benchmark", action="store_true")
    parser.add_argument("--warmup", type=int, default=120)
    parser.add_argument("--runs", type=int, default=1000)
    parser.add_argument("--repetitions", type=int, default=3)
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()

    results = {}
    if args.export:
        results["export"] = export_model(args.model, args.onnx,
                                         args.width, args.height, args.opset)
    if args.fixture:
        results["validation"] = validate_model(args.onnx, args.fixture,
                                                args.provider)
    if args.benchmark:
        results["benchmark"] = benchmark_model(
            args.onnx, args.width, args.height, args.provider,
            args.warmup, args.runs, args.repetitions)
    rendered = json.dumps(results, indent=2, sort_keys=True)
    print(rendered)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(rendered + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
