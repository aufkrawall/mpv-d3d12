"""Minimal safetensors reader.

The upstream RIFE weights ship as a single safetensors file. That format is a
JSON header plus raw little-endian tensor data, so reading it needs nothing but
numpy - which matters, because requiring torch to build mpv is not acceptable.
"""

from __future__ import annotations

import json
import struct
from pathlib import Path

import numpy as np

# safetensors dtype -> numpy dtype. bfloat16 has no numpy equivalent and is
# handled separately; the RIFE weights are F32 so it never comes up in practice.
_DTYPES = {
    "F64": np.dtype("<f8"),
    "F32": np.dtype("<f4"),
    "F16": np.dtype("<f2"),
    "I64": np.dtype("<i8"),
    "I32": np.dtype("<i4"),
    "I16": np.dtype("<i2"),
    "I8": np.dtype("|i1"),
    "U8": np.dtype("|u1"),
    "BOOL": np.dtype("|u1"),
}


def load(path: Path) -> dict[str, np.ndarray]:
    """Read every tensor. Returns name -> array (fp32 for float inputs)."""
    raw = Path(path).read_bytes()
    if len(raw) < 8:
        raise ValueError(f"{path}: too short to be a safetensors file")
    (header_len,) = struct.unpack_from("<Q", raw, 0)
    if 8 + header_len > len(raw):
        raise ValueError(f"{path}: header length {header_len} exceeds file size")
    header = json.loads(raw[8:8 + header_len].decode("utf-8"))
    header.pop("__metadata__", None)
    base = 8 + header_len

    out: dict[str, np.ndarray] = {}
    for name, info in header.items():
        dtype_name = info["dtype"]
        if dtype_name == "BF16":
            # bfloat16 is the top 16 bits of an fp32; widen by shifting back.
            start, end = info["data_offsets"]
            u16 = np.frombuffer(raw, dtype="<u2", count=(end - start) // 2,
                                offset=base + start).astype(np.uint32)
            arr = (u16 << 16).view(np.float32)
        else:
            if dtype_name not in _DTYPES:
                raise ValueError(f"{name}: unsupported dtype {dtype_name}")
            dtype = _DTYPES[dtype_name]
            start, end = info["data_offsets"]
            count = (end - start) // dtype.itemsize
            arr = np.frombuffer(raw, dtype=dtype, count=count,
                                offset=base + start)
        arr = arr.reshape(info["shape"])
        if arr.dtype.kind == "f" and arr.dtype != np.float32:
            arr = arr.astype(np.float32)
        out[name] = np.ascontiguousarray(arr)
    return out
