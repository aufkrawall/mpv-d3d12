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


def _octave(h: int, w: int, cells: int, rng) -> np.ndarray:
    """One bilinearly upsampled noise octave at `cells` cells across."""
    base = rng.random((cells + 2, cells + 2, 3)).astype(np.float32)
    ys = np.linspace(0, base.shape[0] - 1, h)
    xs = np.linspace(0, base.shape[1] - 1, w)
    y0 = np.floor(ys).astype(int)
    x0 = np.floor(xs).astype(int)
    fy = (ys - y0).astype(np.float32)[:, None, None]
    fx = (xs - x0).astype(np.float32)[None, :, None]
    y1 = np.minimum(y0 + 1, base.shape[0] - 1)
    x1 = np.minimum(x0 + 1, base.shape[1] - 1)
    return (base[np.ix_(y0, x0)] * (1 - fy) * (1 - fx) +
            base[np.ix_(y0, x1)] * (1 - fy) * fx +
            base[np.ix_(y1, x0)] * fy * (1 - fx) +
            base[np.ix_(y1, x1)] * fy * fx)


def make_texture(h: int, w: int, seed: int = 7) -> np.ndarray:
    """Deterministic multi-octave texture.

    Structure at every scale is what makes this a valid test of a
    coarse-to-fine network. A single-frequency texture disappears after the
    coarsest levels downsample it, so those levels have nothing to lock onto
    and the flow they hand to the finer levels is garbage - which looks exactly
    like a broken forward pass but is really a broken fixture.
    """
    rng = np.random.default_rng(seed)
    img = np.zeros((h, w, 3), dtype=np.float32)
    amplitude = 1.0
    total = 0.0
    cells = 2
    while cells <= max(h, w) // 2:
        img += amplitude * _octave(h, w, cells, rng)
        total += amplitude
        amplitude *= 0.6
        cells *= 2
    img /= total
    img -= img.min()
    return np.clip(img / max(img.max(), 1e-6), 0.0, 1.0).astype(np.float32)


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

    # RIFE's --scale divides the pyramid: a smaller value means each block
    # works on a more heavily downsampled input, which is what makes 4K
    # affordable. Multiplying instead makes the finest block *upsample*, i.e.
    # more expensive and worse - the opposite of the intent.
    scales = tuple(s / scale for s in (16, 8, 4, 2, 1))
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

    # The coarsest block sees padded_size/scales[0], then its own conv0
    # downsamples by 4. If that lands near a pixel the pyramid has nothing to
    # estimate from, and the result looks like a broken model rather than a
    # badly chosen configuration.
    mult = IFNet.pad_multiple(scales)
    padded = (size + mult - 1) // mult * mult
    coarsest = padded / scales[0] / 4.0
    print(f"  size            {h}x{w} (padded {padded}), scale {scale}, "
          f"coarsest level {coarsest:.1f} px")
    if coarsest < 4.0:
        print(f"  NOTE: coarsest level is {coarsest:.1f} px - too small to "
              f"estimate motion; use a larger --size for this --scale")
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


# Fixture layout, matching fg_net_validate() in video/out/fg/net.c:
#   char[8] "FGFIX002", u32 w, u32 h, f32 timestep, f32 scale, u32 flow_div,
#   f32 img0[h*w*3], f32 img1[h*w*3], f32 expected[h*w*3]   (all NHWC, LE)
FIXTURE_MAGIC = b"FGFIX002"


def dump_fixture(model: IFNet, path: Path, size: int, scale: float,
                 timestep: float, flow_div: int = 1) -> int:
    """Write an input pair and the reference output for the GPU to match.

    The GPU implementation has to reproduce this bit-for-bit modulo float
    ordering. Comparing against the reference is the only way to catch a
    plausible-looking but wrong forward pass, which is exactly the failure a
    visual check misses.
    """
    h = w = size
    img0 = make_texture(h, w)
    img1 = shift(img0, 6.0, -4.0)
    scales = tuple(s / scale for s in (16, 8, 4, 2, 1))
    out = model(img0[None], img1[None], timestep=timestep, scale_list=scales,
                flow_div=flow_div)
    expected = out["merged"][0]

    with path.open("wb") as fh:
        fh.write(FIXTURE_MAGIC)
        fh.write(np.uint32(w).tobytes())
        fh.write(np.uint32(h).tobytes())
        fh.write(np.float32(timestep).tobytes())
        fh.write(np.float32(scale).tobytes())
        fh.write(np.uint32(flow_div).tobytes())
        for arr in (img0, img1, expected):
            fh.write(np.ascontiguousarray(arr, np.float32).tobytes())

    print(f"wrote {path} - {w}x{h}, scale {scale}, div {flow_div}, "
          f"t={timestep}")
    print(f"  expected output range [{expected.min():.4f}, "
          f"{expected.max():.4f}], mean {expected.mean():.4f}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--model", type=Path, required=True)
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--size", type=int, default=192)
    ap.add_argument("--scale", type=float, default=1.0,
                    help="RIFE's --scale: divides the pyramid, so values below "
                         "1.0 downsample more and cost less (use 0.5 for 4K)")
    ap.add_argument("--img0", type=Path)
    ap.add_argument("--img1", type=Path)
    ap.add_argument("-t", "--timestep", type=float, default=0.5)
    ap.add_argument("-o", "--output", type=Path)
    ap.add_argument("--compute", choices=("fp32", "fp16"), default="fp32",
                    help="emulate GPU activation precision (fp32 accumulate, "
                         "activations rounded to this type between ops)")
    ap.add_argument("--flow-div", type=int, default=1,
                    help="run the whole network on inputs downsampled by this "
                         "factor, warping and merging at full resolution")
    ap.add_argument("--dump-fixture", type=Path,
                    help="write a binary fixture (input pair + expected "
                         "output) for the GPU implementation to check against")
    args = ap.parse_args()

    model, kind = load_model(args.model, args.compute)
    print(f"model: {args.model.name} ({kind}, compute {args.compute})")

    if args.dump_fixture:
        return dump_fixture(model, args.dump_fixture, args.size, args.scale,
                            args.timestep, args.flow_div)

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
