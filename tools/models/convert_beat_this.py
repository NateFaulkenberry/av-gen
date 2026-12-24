#!/usr/bin/env python3
"""Converts a Beat This! checkpoint (CPJKU/beat_this, MIT) to a Core ML model for AV Gen.

  convert_beat_this.py --src <beat_this source dir> --ckpt final0.ckpt --out <dir> [--precision 32|16] [--check]

Run it with the venv that tools/models/fetch_beat_this.py makes (torch, coremltools, einops, rotary-embedding-torch).
It writes <out>/BeatThis.mlpackage and <out>/model_info.json (frames per chunk, border, spectrogram settings).

Why it patches two things: coremltools 9 cannot read the rotary embedding library's einsum or its cached, mutable
frequency buffer, nor torch.export's `alias` node. The rotary patch computes the same rotation from constants, so the
numbers are the model's own (--check compares the result with PyTorch).
"""
import argparse
import json
import sys

import numpy as np
import torch

CHUNK = 1500   # frames of 20 ms: the model's own training length and the reference's inference chunk
BORDER = 6


def patch_rotary():
    import rotary_embedding_torch.rotary_embedding_torch as rt

    def rotate(self, t, seq_dim=None, offset=0, scale=None, inverse=False):
        n = t.shape[-2]
        pos = torch.arange(n, dtype=torch.float32).unsqueeze(-1)        # (n, 1)
        ang = pos * self.freqs.float().unsqueeze(0)                     # (n, d/2)
        ang = ang.repeat_interleave(2, dim=-1)                          # (n, d): pairs share an angle
        cos, sin = ang.cos(), ang.sin()
        x = t.reshape(*t.shape[:-1], t.shape[-1] // 2, 2)
        rot = torch.stack((-x[..., 1], x[..., 0]), dim=-1).reshape(t.shape)
        return t * cos + rot * sin

    rt.RotaryEmbedding.rotate_queries_or_keys = rotate


def register_alias():
    from coremltools.converters.mil import Builder as mb
    from coremltools.converters.mil.frontend.torch.ops import _get_inputs
    from coremltools.converters.mil.frontend.torch.torch_op_registry import register_torch_op

    @register_torch_op
    def alias(context, node):
        context.add(mb.identity(x=_get_inputs(context, node, expected=1)[0], name=node.name))


class Wrapper(torch.nn.Module):
    def __init__(self, m):
        super().__init__()
        self.m = m

    def forward(self, x):
        o = self.m(x)
        return o["beat"], o["downbeat"]


def check(torch_model, package, precision):
    """The converted model must give PyTorch's logits on a fixed, noisy spectrogram. The rotary patch is process-wide and
    is the library's own rotation written with constants, so `torch_model` is the reference network."""
    import coremltools as ct
    g = torch.Generator().manual_seed(7)
    x = torch.rand(1, CHUNK, 128, generator=g) * 3.0
    with torch.inference_mode():
        ref = torch_model(x)
    # float16 overflows on the GPU in this network (measured), so a half-precision file is checked where it will run
    units = ct.ComputeUnit.ALL if precision == "32" else ct.ComputeUnit.CPU_AND_NE
    out = ct.models.MLModel(package, compute_units=units).predict({"spect": x.numpy()})
    diff = max(float(np.abs(out["beat"] - ref["beat"].numpy()).max()),
               float(np.abs(out["downbeat"] - ref["downbeat"].numpy()).max()))
    limit = 1e-2 if precision == "32" else 2.0
    print("check: largest logit difference from PyTorch %.5f (limit %.2f)" % (diff, limit))
    if diff > limit:
        sys.exit("convert_beat_this: the converted model does not match PyTorch")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True)
    ap.add_argument("--ckpt", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--precision", default="32", choices=["16", "32"])
    ap.add_argument("--check", action="store_true", help="compare the converted model with PyTorch and fail if it differs")
    a = ap.parse_args()
    sys.path.insert(0, a.src)
    import coremltools as ct
    from beat_this.inference import load_model

    patch_rotary()
    register_alias()
    m = load_model(a.ckpt, "cpu").eval()
    w = Wrapper(m).eval()
    x = torch.zeros(1, CHUNK, 128)
    ep = torch.export.export(w, (x,), strict=True).run_decompositions({})
    ml = ct.convert(
        ep,
        inputs=[ct.TensorType(name="spect", shape=(1, CHUNK, 128), dtype=np.float32)],
        outputs=[ct.TensorType(name="beat", dtype=np.float32), ct.TensorType(name="downbeat", dtype=np.float32)],
        compute_precision=ct.precision.FLOAT16 if a.precision == "16" else ct.precision.FLOAT32,
        minimum_deployment_target=ct.target.macOS15,
        convert_to="mlprogram",
    )
    import os
    os.makedirs(a.out, exist_ok=True)
    package = os.path.join(a.out, "BeatThis.mlpackage")
    ml.save(package)
    if a.check:
        check(m, package, a.precision)
    with open(os.path.join(a.out, "model_info.json"), "w") as f:
        json.dump({"chunkFrames": CHUNK, "borderFrames": BORDER, "bins": 128, "precision": a.precision,
                   "torch": torch.__version__, "coremltools": ct.__version__}, f)


if __name__ == "__main__":
    main()
