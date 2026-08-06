#!/usr/bin/env python3
"""Convert upstream frame-interpolation weights into the runtime blob.

    fg-convert-model.py model.safetensors -o rife425.fgm [--dtype fp16]
    fg-convert-model.py model.safetensors -o rife425.fgm --c-array weights.c

The upstream RIFE 4.25 weights are MIT-licensed (code and weights) and ship as
a single safetensors file, so this needs neither torch nor a network at build
time - only the file. See llm-wiki/frame-generation.md.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from fg import blob, safetensors                       # noqa: E402
from fg.ifnet import IFNet                             # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input", type=Path, help="upstream .safetensors")
    ap.add_argument("-o", "--output", type=Path, required=True,
                    help="runtime blob to write")
    ap.add_argument("--dtype", choices=("fp32", "fp16"), default="fp32",
                    help="weight storage precision (default fp32; RIFE's "
                         "coarse-to-fine flow is documented as fp16-sensitive, "
                         "so verify with fg-reference.py before using fp16)")
    ap.add_argument("--c-array", type=Path,
                    help="also emit a C array so the blob links into mpv.exe")
    ap.add_argument("--symbol", default="fg_model_rife425",
                    help="C array symbol name")
    args = ap.parse_args()

    if not args.input.is_file():
        print(f"error: {args.input} not found", file=sys.stderr)
        return 1

    tensors = safetensors.load(args.input)
    print(f"read {len(tensors)} tensors from {args.input.name}")

    # Fail here rather than at runtime on the GPU: a missing tensor in a blob
    # is a build-time mistake, and it is far cheaper to catch it now.
    missing = [k for k in IFNet.expected_keys() if k not in tensors]
    if missing:
        print(f"error: input is not a RIFE 4.25 IFNet: missing "
              f"{len(missing)} tensor(s), first {missing[0]}", file=sys.stderr)
        return 1
    extra = sorted(set(tensors) - set(IFNet.expected_keys()))
    if extra:
        print(f"note: ignoring {len(extra)} unrecognised tensor(s), "
              f"first {extra[0]}")
        tensors = {k: v for k, v in tensors.items()
                   if k in set(IFNet.expected_keys())}

    dtype = blob.DTYPE_F16 if args.dtype == "fp16" else blob.DTYPE_F32
    args.output.parent.mkdir(parents=True, exist_ok=True)
    info = blob.write(args.output, tensors, dtype=dtype)
    print(f"wrote {args.output} - {info['tensors']} tensors, "
          f"{info['bytes'] / 1e6:.1f} MB ({info['dtype']})")

    if args.c_array:
        args.c_array.parent.mkdir(parents=True, exist_ok=True)
        blob.write_c_array(args.c_array, args.output, args.symbol)
        print(f"wrote {args.c_array} (symbol {args.symbol})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
