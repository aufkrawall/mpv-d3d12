#!/usr/bin/env python3
"""Run and validate the numpy IFNet reference.

    fg-reference.py --model rife425.fgm --selftest
    fg-reference.py --model rife425.fgm --img0 a.png --img1 b.png -o mid.png

The self-test is the one that matters. It builds a textured frame, translates
it by a known offset, and asks the network to interpolate the pair. Because the
motion is known exactly, the recovered flow can be checked against it - which
validates the whole forward pass end to end. Getting a layer wrong (an
activation, a stride, the pixel-shuffle channel order, the align_corners
convention) does not produce slightly worse output, it produces flow that does
not track the motion at all, so this catches architecture mistakes that a
"looks plausible" eyeball check would miss.
"""

from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

from fg import blob, safetensors                       # noqa: E402
from fg.ifnet import IFNet, warp                       # noqa: E402


def load_model(path: Path, compute: str = "fp32") -> tuple[IFNet, str]:
    if path.suffix == ".safetensors":
        return IFNet(safetensors.load(path), compute), "safetensors"
    header, tensors = blob.read(path)
    return IFNet(tensors, compute), f"blob {header['dtype']}"


def make_texture(h: int, w: int, seed: int = 7) -> np.ndarray:
    """Deterministic broadband texture: flow estimation needs real detail."""
    rng = np.random.default_rng(seed)
    base = rng.random((h // 8 + 2, w // 8 + 2, 3)).astype(np.float32)
    ys = np.linspace(0, base.shape[0] - 1, h)
    xs = np.linspace(0, base.shape[1] - 1, w)
    y0 = np.floor(ys).astype(int)
    x0 = np.floor(xs).astype(int)
    fy = (ys - y0).astype(np.float32)[:, None, None]
    fx = (xs - x0).astype(np.float32)[None, :, None]
    y1 = np.minimum(y0 + 1, base.shape[0] - 1)
    x1 = np.minimum(x0 + 1, base.shape[1] - 1)
    smooth = (base[np.ix_(y0, x0)] * (1 - fy) * (1 - fx) +
              base[np.ix_(y0, x1)] * (1 - fy) * fx +
              base[np.ix_(y1, x0)] * fy * (1 - fx) +
              base[np.ix_(y1, x1)] * fy * fx)
    # Add fine detail so the finest pyramid level has something to lock onto.
    gy, gx = np.mgrid[0:h, 0:w].astype(np.float32)
    fine = 0.15 * np.sin(gx * 0.7)[..., None] * np.cos(gy * 0.5)[..., None]
    return np.clip(smooth + fine, 0.0, 1.0).astype(np.float32)


def shift(img: np.ndarray, dx: float, dy: float) -> np.ndarray:
    """Translate content by (dx, dy) pixels using the reference warp."""
    h, w = img.shape[:2]
    flow = np.zeros((1, h, w, 2), dtype=np.float32)
    flow[..., 0] = -dx
    flow[..., 1] = -dy
    return warp(img[None], flow)[0]


def psnr(a: np.ndarray, b: np.ndarray) -> float:
    mse = float(np.mean((a - b) ** 2))
    return 99.0 if mse <= 1e-12 else float(10.0 * np.log10(1.0 / mse))


def selftest(model: IFNet, size: int, scale: float) -> int:
    h = w = size
    dx, dy = 6.0, -4.0
    img0 = make_texture(h, w)
    img1 = shift(img0, dx, dy)
    truth = shift(img0, dx / 2.0, dy / 2.0)

    scales = tuple(s * scale for s in (16, 8, 4, 2, 1))
    t0 = time.perf_counter()
    out = model(img0[None], img1[None], timestep=0.5, scale_list=scales)
    elapsed = time.perf_counter() - t0

    # Backward warp: to move content right by dx/2, sample dx/2 to the left.
    flow = out["flow"][0]
    interior = (slice(16, h - 16), slice(16, w - 16))
    got = (float(np.mean(flow[interior][..., 0])),
           float(np.mean(flow[interior][..., 1])))
    want = (-dx / 2.0, -dy / 2.0)
    err = max(abs(got[0] - want[0]), abs(got[1] - want[1]))

    quality = psnr(out["merged"][0][interior], truth[interior])
    baseline = psnr(((img0 + img1) / 2.0)[interior], truth[interior])

    print(f"  size            {h}x{w}, scale {scale}")
    print(f"  forward pass    {elapsed:.2f} s (numpy reference)")
    print(f"  flow measured   ({got[0]:+.2f}, {got[1]:+.2f}) px")
    print(f"  flow expected   ({want[0]:+.2f}, {want[1]:+.2f}) px")
    print(f"  flow error      {err:.3f} px")
    print(f"  interp PSNR     {quality:.1f} dB")
    print(f"  blend PSNR      {baseline:.1f} dB  (what --frame-gen=blend gets)")

    errors = []
    if err > 0.75:
        errors.append(f"recovered flow is off by {err:.2f} px - the forward "
                      f"pass does not match the architecture")
    if quality < baseline + 3.0:
        errors.append(f"interpolation ({quality:.1f} dB) is not meaningfully "
                      f"better than a linear blend ({baseline:.1f} dB)")
    if not np.isfinite(out["merged"]).all():
        errors.append("output contains non-finite values")

    for e in errors:
        print(f"  FAIL: {e}")
    return 1 if errors else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--model", type=Path, required=True)
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--size", type=int, default=192)
    ap.add_argument("--scale", type=float, default=1.0,
                    help="pyramid scale multiplier (RIFE's --scale)")
    ap.add_argument("--img0", type=Path)
    ap.add_argument("--img1", type=Path)
    ap.add_argument("-t", "--timestep", type=float, default=0.5)
    ap.add_argument("-o", "--output", type=Path)
    ap.add_argument("--compute", choices=("fp32", "fp16"), default="fp32",
                    help="emulate GPU activation precision (fp32 accumulate, "
                         "activations rounded to this type between ops)")
    args = ap.parse_args()

    model, kind = load_model(args.model, args.compute)
    print(f"model: {args.model.name} ({kind}, compute {args.compute})")

    if args.selftest:
        return selftest(model, args.size, args.scale)

    if not (args.img0 and args.img1 and args.output):
        ap.error("need --selftest, or --img0/--img1/-o")

    try:
        from PIL import Image
    except ImportError:
        print("error: --img0/--img1 needs Pillow", file=sys.stderr)
        return 1
    a = np.asarray(Image.open(args.img0).convert("RGB"), np.float32) / 255.0
    b = np.asarray(Image.open(args.img1).convert("RGB"), np.float32) / 255.0
    out = model(a[None], b[None], timestep=args.timestep)
    mid = np.clip(out["merged"][0] * 255.0, 0, 255).astype(np.uint8)
    Image.fromarray(mid).save(args.output)
    print(f"wrote {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
