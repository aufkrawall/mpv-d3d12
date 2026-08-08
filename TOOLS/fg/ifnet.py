"""RIFE 4.25 IFNet - numpy reference implementation.

Ground truth for the GPU kernels. Correctness matters here, speed does not:
every op is written the obvious way so a divergence is easy to localise.

Architecture (pinned against the upstream v4.25 source):

    Head:    cnn0 Conv(3->16, k3 s2 p1) -> cnn1 Conv(16->16, k3 s1 p1)
             -> cnn2 Conv(16->16, k3 s1 p1) -> cnn3 ConvT(16->4, k4 s2 p1)
             LeakyReLU(0.2) after cnn0..2, none after cnn3.
    Conv:    Conv2d + LeakyReLU(0.2)
    ResConv: LeakyReLU(conv(x) * beta + x)
    IFBlock: downsample by 1/scale, optionally concat flow*(1/scale),
             conv0[0] (in -> c/2, s2), conv0[1] (c/2 -> c, s2),
             8x ResConv, ConvT(c -> 52, k4 s2 p1), PixelShuffle(2),
             upsample by scale; flow = out[:4] * scale, mask = out[4:5],
             feat = out[5:]
    IFNet:   5 blocks, c = [192,128,96,64,32], scales (16,8,4,2,1)

All tensors are NHWC. Conv weights are [out, kH, kW, in].
`interpolate` uses align_corners=False; `warp` uses align_corners=True with
border padding - these differ, and mixing them up silently shifts the image by
a fraction of a pixel, which shows up as a soft doubling on fine detail.
"""

from __future__ import annotations

import numpy as np

SLOPE = 0.2
SCALE_LIST = (16, 8, 4, 2, 1)
BLOCK_CHANNELS = (192, 128, 96, 64, 32)


# --- primitive ops ---------------------------------------------------------

def lrelu(x: np.ndarray) -> np.ndarray:
    return np.where(x >= 0, x, x * SLOPE)


def conv2d(x: np.ndarray, w: np.ndarray, b: np.ndarray, stride: int = 1,
           pad: int = 1) -> np.ndarray:
    """NHWC convolution. w: [out, kH, kW, in] (im2col + one matmul)."""
    n, h, width, cin = x.shape
    o, kh, kw, wi = w.shape
    assert wi == cin, f"conv2d channel mismatch: x has {cin}, w wants {wi}"
    if pad:
        x = np.pad(x, ((0, 0), (pad, pad), (pad, pad), (0, 0)))
    oh = (x.shape[1] - kh) // stride + 1
    ow = (x.shape[2] - kw) // stride + 1

    # Strided view of every patch, then collapse to [N*oh*ow, kh*kw*cin].
    s = x.strides
    patches = np.lib.stride_tricks.as_strided(
        x,
        shape=(n, oh, ow, kh, kw, cin),
        strides=(s[0], s[1] * stride, s[2] * stride, s[1], s[2], s[3]),
        writeable=False,
    )
    cols = patches.reshape(n * oh * ow, kh * kw * cin)
    mat = w.reshape(o, kh * kw * cin).T
    return (cols @ mat).reshape(n, oh, ow, o) + b.reshape(1, 1, 1, o)


def conv_transpose2d(x: np.ndarray, w: np.ndarray, b: np.ndarray,
                     stride: int = 2, pad: int = 1) -> np.ndarray:
    """NHWC transposed convolution. w: [out, kH, kW, in]."""
    n, h, width, cin = x.shape
    o, kh, kw, wi = w.shape
    assert wi == cin, f"convT channel mismatch: x has {cin}, w wants {wi}"
    oh = (h - 1) * stride - 2 * pad + kh
    ow = (width - 1) * stride - 2 * pad + kw
    out = np.zeros((n, oh, ow, o), dtype=np.float32)

    ys = np.arange(h) * stride
    xs = np.arange(width) * stride
    for ky in range(kh):
        yy = ys + ky - pad
        my = (yy >= 0) & (yy < oh)
        if not my.any():
            continue
        for kx in range(kw):
            xx = xs + kx - pad
            mx_ = (xx >= 0) & (xx < ow)
            if not mx_.any():
                continue
            # [N,h,w,cin] @ [cin,o] -> contribution of this kernel tap.
            contrib = x[:, my][:, :, mx_] @ w[:, ky, kx, :].T
            idx_y = yy[my][:, None]
            idx_x = xx[mx_][None, :]
            out[:, idx_y, idx_x, :] += contrib
    return out + b.reshape(1, 1, 1, o)


def pixel_shuffle(x: np.ndarray, r: int) -> np.ndarray:
    """[N,H,W,C*r^2] -> [N,H*r,W*r,C] with torch's (C,r,r) channel order."""
    n, h, w, c_in = x.shape
    c = c_in // (r * r)
    x = x.reshape(n, h, w, c, r, r)
    x = np.transpose(x, (0, 1, 4, 2, 5, 3))
    return x.reshape(n, h * r, w * r, c)


def _axis_coords(out: int, in_: int, align_corners: bool) -> np.ndarray:
    dst = np.arange(out, dtype=np.float32)
    if align_corners:
        scale = (in_ - 1) / (out - 1) if out > 1 else 0.0
        return dst * scale
    return (dst + 0.5) * (in_ / out) - 0.5


def _resize_axis(x: np.ndarray, axis: int, out: int,
                 align_corners: bool) -> np.ndarray:
    in_ = x.shape[axis]
    if in_ == out:
        return x
    src = _axis_coords(out, in_, align_corners)
    i0 = np.floor(src)
    w1 = (src - i0).astype(np.float32)
    w0 = 1.0 - w1
    i0c = np.clip(i0, 0, in_ - 1).astype(np.int32)
    i1c = np.clip(i0 + 1, 0, in_ - 1).astype(np.int32)
    shape = [1] * x.ndim
    shape[axis] = out
    g0 = np.take(x, i0c, axis=axis)
    g1 = np.take(x, i1c, axis=axis)
    return g0 * w0.reshape(shape) + g1 * w1.reshape(shape)


def interpolate(x: np.ndarray, scale_factor: float = None,
                size: tuple[int, int] = None,
                align_corners: bool = False) -> np.ndarray:
    """Bilinear resize of the spatial axes of an NHWC array."""
    n, h, w, c = x.shape
    if size is not None:
        oh, ow = size
    else:
        oh, ow = int(round(h * scale_factor)), int(round(w * scale_factor))
    x = _resize_axis(x, 1, oh, align_corners)
    return _resize_axis(x, 2, ow, align_corners)


def warp(src: np.ndarray, flow: np.ndarray) -> np.ndarray:
    """Backward warp. src: [N,H,W,C]; flow: [N,H,W,2] in pixels (x, y).

    grid_sample equivalent with align_corners=True and border padding.
    """
    n, h, w, c = src.shape
    gx = np.linspace(-1.0, 1.0, w, dtype=np.float32).reshape(1, 1, w)
    gy = np.linspace(-1.0, 1.0, h, dtype=np.float32).reshape(1, h, 1)
    # Flow is in pixels; the grid is normalized, hence the (size-1)/2 divisor.
    nx = gx + flow[..., 0] / ((w - 1.0) / 2.0)
    ny = gy + flow[..., 1] / ((h - 1.0) / 2.0)

    ix = (nx + 1) * 0.5 * (w - 1)
    iy = (ny + 1) * 0.5 * (h - 1)
    x0 = np.floor(ix)
    y0 = np.floor(iy)
    wx1 = (ix - x0).astype(np.float32)
    wy1 = (iy - y0).astype(np.float32)
    wx0 = 1.0 - wx1
    wy0 = 1.0 - wy1
    x0c = np.clip(x0, 0, w - 1).astype(np.int32)
    x1c = np.clip(x0 + 1, 0, w - 1).astype(np.int32)
    y0c = np.clip(y0, 0, h - 1).astype(np.int32)
    y1c = np.clip(y0 + 1, 0, h - 1).astype(np.int32)

    bidx = np.arange(n).reshape(n, 1, 1)
    v00 = src[bidx, y0c, x0c]
    v01 = src[bidx, y0c, x1c]
    v10 = src[bidx, y1c, x0c]
    v11 = src[bidx, y1c, x1c]
    return (v00 * (wy0 * wx0)[..., None] + v01 * (wy0 * wx1)[..., None] +
            v10 * (wy1 * wx0)[..., None] + v11 * (wy1 * wx1)[..., None])


def sigmoid(x: np.ndarray) -> np.ndarray:
    return 1.0 / (1.0 + np.exp(-x))


# --- model -----------------------------------------------------------------

class IFNet:
    """Weights are the name -> array mapping from `blob.read` or safetensors.

    `compute_dtype` emulates what a GPU kernel does with reduced precision:
    activations are rounded to that type between ops while each convolution
    still accumulates in fp32, which is how an fp16 kernel with fp32
    accumulators behaves. Use it to decide the GPU precision from measurement
    instead of assumption - the upstream model card warns that RIFE's
    coarse-to-fine flow is fp16-sensitive, and this is how that gets checked.
    """

    def __init__(self, weights: dict[str, np.ndarray],
                 compute_dtype: str = "fp32"):
        self.w = weights
        if compute_dtype not in ("fp32", "fp16"):
            raise ValueError(f"unsupported compute dtype {compute_dtype}")
        self.cdt = np.float16 if compute_dtype == "fp16" else None
        missing = [k for k in self.expected_keys() if k not in weights]
        if missing:
            raise ValueError(
                f"model is missing {len(missing)} tensor(s), first: "
                f"{missing[0]}")

    def _q(self, x: np.ndarray) -> np.ndarray:
        """Round an activation to the compute precision."""
        if self.cdt is None:
            return x
        return x.astype(self.cdt).astype(np.float32)

    @staticmethod
    def expected_keys() -> list[str]:
        keys = []
        for m in ("cnn0", "cnn1", "cnn2", "cnn3"):
            keys += [f"encode.{m}.weight", f"encode.{m}.bias"]
        for b in range(5):
            for j in range(2):
                keys += [f"block{b}.conv0.{j}.conv.weight",
                         f"block{b}.conv0.{j}.conv.bias"]
            for j in range(8):
                keys += [f"block{b}.convblock.{j}.conv.weight",
                         f"block{b}.convblock.{j}.conv.bias",
                         f"block{b}.convblock.{j}.beta"]
            keys += [f"block{b}.lastconv.weight", f"block{b}.lastconv.bias"]
        return keys

    def _conv(self, prefix: str, x, stride=1, pad=1):
        return conv2d(x, self.w[f"{prefix}.weight"], self.w[f"{prefix}.bias"],
                      stride, pad)

    def encode(self, img: np.ndarray) -> np.ndarray:
        x = self._q(lrelu(self._conv("encode.cnn0", img, stride=2)))
        x = self._q(lrelu(self._conv("encode.cnn1", x)))
        x = self._q(lrelu(self._conv("encode.cnn2", x)))
        return self._q(conv_transpose2d(x, self.w["encode.cnn3.weight"],
                                        self.w["encode.cnn3.bias"],
                                        stride=2, pad=1))

    def block(self, idx: int, x: np.ndarray, flow: np.ndarray | None,
              scale: float):
        p = f"block{idx}"
        x = interpolate(x, scale_factor=1.0 / scale, align_corners=False)
        if flow is not None:
            flow = interpolate(flow, scale_factor=1.0 / scale,
                               align_corners=False) * (1.0 / scale)
            x = np.concatenate([x, flow], axis=-1)
        feat = self._q(lrelu(self._conv(f"{p}.conv0.0.conv", x, stride=2)))
        feat = self._q(lrelu(self._conv(f"{p}.conv0.1.conv", feat, stride=2)))
        for j in range(8):
            q = f"{p}.convblock.{j}"
            beta = self.w[f"{q}.beta"].reshape(1, 1, 1, -1)
            feat = self._q(lrelu(self._conv(f"{q}.conv", feat) * beta + feat))
        tmp = conv_transpose2d(feat, self.w[f"{p}.lastconv.weight"],
                               self.w[f"{p}.lastconv.bias"], stride=2, pad=1)
        tmp = pixel_shuffle(tmp, 2)
        tmp = interpolate(tmp, scale_factor=scale, align_corners=False)
        return tmp[..., :4] * scale, tmp[..., 4:5], tmp[..., 5:]

    @staticmethod
    def pad_multiple(scale_list: tuple = SCALE_LIST) -> int:
        """Input size multiple required for the pyramid to round-trip exactly.

        Each block downsamples by `scale`, runs a /4 encoder, then upsamples by
        `scale` again. That only returns to the original size when the size is
        divisible by the scale, so the input has to be padded up. Upstream
        hardcodes 64, which is `max(16, ...) * 4` for the default pyramid; with
        a `--scale` below 1.0 the scales grow and so does this. Getting it
        wrong does not degrade gracefully - the round-trip lands on a different
        resolution and the warp fails outright. Note 1080 is not a multiple of
        64, so real content needs this, not just odd test sizes.
        """
        return int(max(scale_list)) * 4

    def __call__(self, img0: np.ndarray, img1: np.ndarray,
                 timestep: float = 0.5,
                 scale_list: tuple = SCALE_LIST,
                 flow_div: int = 1) -> dict:
        """img0/img1: [N,H,W,3] in [0,1]. Returns the merged frame and state.

        With `flow_div` above 1 the whole network - head encoder included -
        runs on inputs downsampled by that factor, and only the final backward
        warp and merge happen at full resolution. Flow is in pixels, so
        upsampling the field also multiplies its magnitude. This is what makes
        4K affordable: at flow_div 1 most of the cost is full-resolution work
        (the head encoder and the per-level warps), and that all scales with
        the square of the divisor while the flow field itself is smooth enough
        to survive being computed coarsely.
        """
        n, h0, w0, _ = img0.shape
        full0, full1 = img0, img1
        if flow_div > 1:
            img0 = interpolate(img0, scale_factor=1.0 / flow_div,
                               align_corners=False)
            img1 = interpolate(img1, scale_factor=1.0 / flow_div,
                               align_corners=False)
        _, hs, ws, _ = img0.shape
        mult = self.pad_multiple(scale_list)
        ph = (-hs) % mult
        pw = (-ws) % mult
        if ph or pw:
            pad = ((0, 0), (0, ph), (0, pw), (0, 0))
            img0 = np.pad(img0, pad, mode="edge")
            img1 = np.pad(img1, pad, mode="edge")
        n, h, w, _ = img0.shape
        ts = np.full((n, h, w, 1), float(timestep), dtype=np.float32)

        f0 = self.encode(img0)
        f1 = self.encode(img1)
        flow = mask = feat = None
        warped0, warped1 = img0, img1

        for i in range(5):
            if flow is None:
                x = np.concatenate([img0, img1, f0, f1, ts], axis=-1)
                flow, mask, feat = self.block(i, x, None, scale_list[i])
            else:
                wf0 = warp(f0, flow[..., :2])
                wf1 = warp(f1, flow[..., 2:4])
                x = np.concatenate([warped0, warped1, wf0, wf1, ts, mask, feat],
                                   axis=-1)
                fd, mask, feat = self.block(i, x, flow, scale_list[i])
                # The coarse-to-fine residual accumulates across all five
                # levels; this is the step the upstream model card calls
                # fp16-sensitive, so it is quantized like everything else
                # rather than being quietly exempted.
                flow = self._q(flow + fd)
            warped0 = warp(img0, flow[..., :2])
            warped1 = warp(img1, flow[..., 2:4])

        if flow_div > 1:
            # Back to full resolution. The flow is in pixels, so rescaling the
            # field has to scale its magnitude by the same factor; forgetting
            # that makes the motion come out too small, which looks like a
            # weak model rather than a bug.
            _, fh, fw, _ = full0.shape
            flow = interpolate(flow, size=(fh, fw),
                               align_corners=False) * flow_div
            mask = interpolate(mask, size=(fh, fw), align_corners=False)
            warped0 = warp(full0, flow[..., :2])
            warped1 = warp(full1, flow[..., 2:4])

        m = sigmoid(mask)
        merged = warped0 * m + warped1 * (1.0 - m)
        crop = (slice(None), slice(0, h0), slice(0, w0))
        return {"merged": merged[crop], "flow": flow[crop], "mask": m[crop],
                "warped0": warped0[crop], "warped1": warped1[crop]}
