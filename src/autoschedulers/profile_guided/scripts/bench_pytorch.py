#!/usr/bin/env python3
"""PyTorch reference benchmark harness matching Halide apps/ tensor workloads.

Emits RunGen-compatible timing lines (`Benchmark for <app>_pytorch produces
best case of <sec> sec`) so `eval_apps.py` can interleave PyTorch in the same
balanced ABBA measurement rounds as Halide schedulers.
"""

from __future__ import annotations

import argparse
import sys
import time

SUPPORTED_APPS = (
    "conv_layer",
    "cuda_mat_mul",
    "depthwise_separable_conv",
    "resnet_50",
)


def build_workload(app: str, device, channels_last: bool):
    import torch
    import torch.nn as nn
    import torch.nn.functional as F

    if app == "resnet_50":
        import torchvision.models as models

        model = models.resnet50(weights=None).eval().to(device)
        x = torch.randn(1, 3, 224, 224, device=device, dtype=torch.float32)
        if channels_last:
            model = model.to(memory_format=torch.channels_last)
            x = x.to(memory_format=torch.channels_last)

        def run():
            return F.softmax(model(x), dim=1)

        return run

    if app == "conv_layer":
        # Matches apps/conv_layer/conv_layer_generator.cpp: N=5, CI=128, CO=128, W=100, H=80, valid 3x3 + bias + ReLU
        conv = nn.Conv2d(128, 128, kernel_size=3, padding=0, bias=True).eval().to(device)
        x = torch.randn(5, 128, 82, 102, device=device, dtype=torch.float32)
        if channels_last:
            conv = conv.to(memory_format=torch.channels_last)
            x = x.to(memory_format=torch.channels_last)

        def run():
            return F.relu(conv(x))

        return run

    if app == "depthwise_separable_conv":
        # Matches apps/depthwise_separable_conv: N=4, CI=32, CO=16, W=112, H=112, 3x3 DW + 1x1 PW + bias + ReLU
        dw = nn.Conv2d(32, 32, kernel_size=3, padding=1, groups=32, bias=False).eval().to(device)
        pw = nn.Conv2d(32, 16, kernel_size=1, padding=0, bias=True).eval().to(device)
        x = torch.randn(4, 32, 112, 112, device=device, dtype=torch.float32)
        if channels_last:
            dw = dw.to(memory_format=torch.channels_last)
            pw = pw.to(memory_format=torch.channels_last)
            x = x.to(memory_format=torch.channels_last)

        def run():
            return F.relu(pw(dw(x)))

        return run

    if app == "cuda_mat_mul":
        # Matches apps/cuda_mat_mul/mat_mul_generator.cpp: 1024x1024 FP32 GEMM
        a = torch.randn(1024, 1024, device=device, dtype=torch.float32)
        b = torch.randn(1024, 1024, device=device, dtype=torch.float32)

        def run():
            return torch.matmul(a, b)

        return run

    raise ValueError(f"Unsupported PyTorch benchmark app: {app}")


def synchronize(device_name: str, torch) -> None:
    if device_name == "mps":
        torch.mps.synchronize()
    elif device_name == "cuda":
        torch.cuda.synchronize()


def benchmark_workload(run, device_name: str, min_time: float, torch) -> float:
    with torch.inference_mode():
        # Warmup to trigger kernel compilation, caching allocators, and clocks.
        for _ in range(5):
            _ = run()
        synchronize(device_name, torch)

        # Calibrate inner iteration count so each sample runs for at least min_time / 3.
        t0 = time.perf_counter()
        _ = run()
        synchronize(device_name, torch)
        one_call = max(1e-6, time.perf_counter() - t0)
        iters = max(3, int(round((min_time / 3.0) / one_call)))

        best = float("inf")
        deadline = time.perf_counter() + max(min_time, 0.1)
        samples = 0
        while samples < 3 or time.perf_counter() < deadline:
            synchronize(device_name, torch)
            ts = time.perf_counter()
            for _ in range(iters):
                _ = run()
            synchronize(device_name, torch)
            dt = (time.perf_counter() - ts) / iters
            if dt < best:
                best = dt
            samples += 1
            if samples >= 10:
                break
    return best


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", required=True, choices=SUPPORTED_APPS)
    parser.add_argument("--device", default="cpu", choices=("cpu", "mps", "cuda"))
    parser.add_argument("--benchmark-min-time", type=float, default=0.5)
    parser.add_argument(
        "--nchw",
        action="store_true",
        help="Use NCHW memory format instead of NHWC channels_last (Halide uses channels-innermost NHWC).",
    )
    parser.add_argument(
        "--threads",
        type=int,
        default=0,
        help="Override torch.set_num_threads() on CPU (0 keeps PyTorch default).",
    )
    args = parser.parse_args()

    import torch

    if args.device == "mps" and not torch.backends.mps.is_available():
        print("PyTorch MPS backend is not available on this host.", file=sys.stderr)
        return 2
    if args.device == "cuda" and not torch.cuda.is_available():
        print("PyTorch CUDA backend is not available on this host.", file=sys.stderr)
        return 2
    if args.device == "cpu" and args.threads > 0:
        torch.set_num_threads(args.threads)

    device = torch.device(args.device)
    run = build_workload(args.app, device, channels_last=not args.nchw)
    best_sec = benchmark_workload(run, args.device, args.benchmark_min_time, torch)
    print(f"Benchmark for {args.app}_pytorch produces best case of {best_sec:.9g} sec")
    return 0


if __name__ == "__main__":
    sys.exit(main())
