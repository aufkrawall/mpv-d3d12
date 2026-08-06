"""The compact weight blob the D3D12 frame generator consumes.

Design notes:

- Self-describing (names kept) so the blob stays debuggable and the converter
  stays reusable, even though the runtime knows the architecture statically.
- Tensor data is 16-byte aligned so it can be uploaded to a D3D12 buffer
  without repacking.
- Conv weights keep the upstream `[out, kH, kW, in]` layout. Input channels are
  innermost, which is the order a conv kernel accumulates in, so a thread
  reading consecutive input channels reads consecutive memory.
- fp16 storage is optional and off by default. The upstream model card warns
  that RIFE's coarse-to-fine flow is fp16-sensitive, so precision is a
  measured decision, not an assumption - see `--dtype` in fg-convert-model.py.
"""

from __future__ import annotations

import struct
from dataclasses import dataclass
from pathlib import Path

import numpy as np

MAGIC = b"MPVFGNET"
VERSION = 1
ARCH_RIFE_IFNET_425 = 1

DTYPE_F32 = 0
DTYPE_F16 = 1
_NP_DTYPE = {DTYPE_F32: np.float32, DTYPE_F16: np.float16}

KIND_CONV = 0    # [out, kH, kW, in]
KIND_BIAS = 1    # [out]
KIND_BETA = 2    # [channels]

_HEADER = "<8sIIIIIIII"          # magic, version, arch, dtype, count, 4 offsets
_HEADER_SIZE = struct.calcsize(_HEADER)
_ENTRY = "<IIIIIIQQ"             # name_off, kind, dims[4], data_off, data_size
_ENTRY_SIZE = struct.calcsize(_ENTRY)
_ALIGN = 16


@dataclass
class Tensor:
    name: str
    kind: int
    dims: tuple[int, int, int, int]
    data: np.ndarray


def _classify(name: str, arr: np.ndarray) -> tuple[int, tuple[int, int, int, int]]:
    if name.endswith(".beta"):
        # Stored as [1,1,1,C] upstream; only the channel count matters.
        return KIND_BETA, (int(arr.size), 1, 1, 1)
    if name.endswith(".bias"):
        return KIND_BIAS, (int(arr.size), 1, 1, 1)
    if arr.ndim != 4:
        raise ValueError(f"{name}: expected a 4D conv weight, got {arr.shape}")
    o, kh, kw, i = (int(v) for v in arr.shape)
    return KIND_CONV, (o, kh, kw, i)


def write(path: Path, tensors: dict[str, np.ndarray], *,
          arch: int = ARCH_RIFE_IFNET_425, dtype: int = DTYPE_F32) -> dict:
    """Serialize `tensors` (name -> fp32 array). Returns a summary dict."""
    if dtype not in _NP_DTYPE:
        raise ValueError(f"unsupported blob dtype {dtype}")
    np_dtype = _NP_DTYPE[dtype]

    entries: list[Tensor] = []
    for name in sorted(tensors):
        arr = np.ascontiguousarray(tensors[name], dtype=np.float32)
        kind, dims = _classify(name, arr)
        entries.append(Tensor(name, kind, dims,
                              arr.astype(np_dtype).reshape(-1)))

    names = bytearray()
    name_offsets: list[int] = []
    for t in entries:
        name_offsets.append(len(names))
        names += t.name.encode("utf-8") + b"\0"

    table_off = _HEADER_SIZE
    names_off = table_off + _ENTRY_SIZE * len(entries)
    data_off = (names_off + len(names) + _ALIGN - 1) // _ALIGN * _ALIGN

    data = bytearray()
    data_offsets: list[int] = []
    for t in entries:
        pad = (-len(data)) % _ALIGN
        data += b"\0" * pad
        data_offsets.append(len(data))
        data += t.data.tobytes()

    out = bytearray()
    out += struct.pack(_HEADER, MAGIC, VERSION, arch, dtype, len(entries),
                       table_off, names_off, data_off, len(data))
    for t, name_off, doff in zip(entries, name_offsets, data_offsets):
        out += struct.pack(_ENTRY, name_off, t.kind, *t.dims, doff,
                           t.data.nbytes)
    out += names
    out += b"\0" * (data_off - len(out))
    out += data

    Path(path).write_bytes(bytes(out))
    return {
        "tensors": len(entries),
        "bytes": len(out),
        "data_bytes": len(data),
        "dtype": "fp16" if dtype == DTYPE_F16 else "fp32",
    }


def read(path: Path) -> tuple[dict, dict[str, np.ndarray]]:
    """Inverse of `write`. Returns (header, name -> fp32 array)."""
    raw = Path(path).read_bytes()
    (magic, version, arch, dtype, count, table_off, names_off, data_off,
     data_size) = struct.unpack_from(_HEADER, raw, 0)
    if magic != MAGIC:
        raise ValueError(f"{path}: not a frame generation model blob")
    if version != VERSION:
        raise ValueError(f"{path}: blob version {version}, expected {VERSION}")
    np_dtype = _NP_DTYPE[dtype]

    tensors: dict[str, np.ndarray] = {}
    for n in range(count):
        (name_off, kind, d0, d1, d2, d3, doff, dsize) = struct.unpack_from(
            _ENTRY, raw, table_off + n * _ENTRY_SIZE)
        end = raw.index(b"\0", names_off + name_off)
        name = raw[names_off + name_off:end].decode("utf-8")
        count_elems = dsize // np.dtype(np_dtype).itemsize
        arr = np.frombuffer(raw, dtype=np_dtype, count=count_elems,
                            offset=data_off + doff).astype(np.float32)
        shape = (d0, d1, d2, d3) if kind == KIND_CONV else (d0,)
        tensors[name] = arr.reshape(shape)

    header = {
        "version": version, "arch": arch, "count": count,
        "dtype": "fp16" if dtype == DTYPE_F16 else "fp32",
        "data_size": data_size,
    }
    return header, tensors


def write_c_array(path: Path, blob: Path, symbol: str) -> None:
    """Emit the blob as a C array so it links into the binary.

    The user requires a single statically linked mpv.exe, so the weights are
    part of the image rather than a file next to it.
    """
    raw = Path(blob).read_bytes()
    with Path(path).open("w", encoding="utf-8", newline="\n") as fh:
        fh.write("// Generated by TOOLS/fg-convert-model.py. Do not edit.\n")
        fh.write("#include <stddef.h>\n#include <stdint.h>\n\n")
        fh.write(f"const size_t {symbol}_size = {len(raw)};\n")
        fh.write(f"const uint8_t {symbol}[] = {{\n")
        for i in range(0, len(raw), 16):
            row = ",".join(f"0x{b:02x}" for b in raw[i:i + 16])
            fh.write(f"    {row},\n")
        fh.write("};\n")
