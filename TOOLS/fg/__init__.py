"""Frame generation model tooling.

`safetensors.py` reads the upstream weights, `blob.py` is the compact runtime
format the D3D12 frame generator consumes, and `ifnet.py` is a numpy reference
implementation of the network used as ground truth for the GPU kernels.

Deliberately dependency-free apart from numpy: the build must not need torch,
and the reference has to be runnable on any machine that can run the tests.
"""
