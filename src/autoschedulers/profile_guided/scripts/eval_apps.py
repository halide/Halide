#!/usr/bin/env python3
"""Sequential evaluation harness for Halide::ProfileGuided across apps/.

Compiles real Halide Generators in apps/ under handwritten schedules, baseline
autoschedulers (Mullapudi2016, Adams2019), and ProfileGuided (PGAS), then
launches each app's RunGen binaries interleaved in balanced (ABBA) order, one
process per launch, so slow drift (thermals, boost clocks, background load)
cancels out of the per-app comparisons. Reports median latency per scheduler,
paired speedups with their noise band, cold/warm tuning overhead, and corpus
geometric mean speedups.

For before/after comparisons of PGAS itself, pass several plugin builds as
`--schedulers pgas@before=<old plugin>,pgas@after=<new plugin>`: both are tuned
and launched in the same ABBA rounds and reported as paired ratios.
"""

from __future__ import annotations

import argparse
import array
import ast
import contextlib
import hashlib
import json
import math
import os
import pathlib
import random
import re
import shutil
import statistics
import struct
import subprocess
import sys
import time
from dataclasses import asdict, dataclass, field

REPO_ROOT = pathlib.Path(__file__).resolve().parents[4]


@dataclass(frozen=True)
class AppSpec:
    name: str
    generator_source: str
    generator_name: str
    extra_params: tuple[str, ...] = ()
    rungen_args: tuple[str, ...] = ()
    needs_tools_link: bool = True
    gpu_only: bool = False
    cpu_only_manual: bool = False
    # False when the generator's manual schedule is CPU-only so GPU runs skip `manual`.
    has_gpu_manual: bool = True
    # The generator has an `interface_facts=auto|on|off` GeneratorParam.
    has_interface_facts: bool = False


PYTORCH_SUPPORTED_APPS = frozenset(
    {"conv_layer", "cuda_mat_mul", "depthwise_separable_conv", "resnet_50"}
)


APPS_CORPUS: tuple[AppSpec, ...] = (
    AppSpec("bgu", "apps/bgu/bgu_generator.cpp", "bgu"),
    AppSpec(
        "bilateral_grid",
        "apps/bilateral_grid/bilateral_grid_generator.cpp",
        "bilateral_grid",
    ),
    AppSpec(
        "camera_pipe",
        "apps/camera_pipe/camera_pipe_generator.cpp",
        "camera_pipe",
        has_interface_facts=True,
    ),
    AppSpec("compositing", "apps/compositing/compositing_generator.cpp", "compositing"),
    AppSpec("conv_layer", "apps/conv_layer/conv_layer_generator.cpp", "conv_layer"),
    AppSpec(
        "cuda_mat_mul",
        "apps/cuda_mat_mul/mat_mul_generator.cpp",
        "mat_mul",
        extra_params=(
            "size=1024",
            "A.type=float32",
            "B.type=float32",
            "out.type=float32",
        ),
        rungen_args=(
            "--output_extents=[1024,1024]",
            "A=zero:[1024,1024]",
            "B=zero:[1024,1024]",
        ),
        gpu_only=True,
        has_interface_facts=True,
    ),
    AppSpec(
        "depthwise_separable_conv",
        "apps/depthwise_separable_conv/depthwise_separable_conv_generator.cpp",
        "depthwise_separable_conv",
        rungen_args=(
            "--output_extents=[16,112,112,4]",
            "input=zero:[32,112,112,4]",
            "depthwise_filter=zero:[1,32,3,3]",
            "pointwise_filter=zero:[16,32]",
            "bias=zero:[16]",
        ),
        has_interface_facts=True,
    ),
    AppSpec("harris", "apps/harris/harris_generator.cpp", "harris"),
    AppSpec("hist", "apps/hist/hist_generator.cpp", "hist"),
    AppSpec("iir_blur", "apps/iir_blur/iir_blur_generator.cpp", "iir_blur"),
    AppSpec("interpolate", "apps/interpolate/interpolate_generator.cpp", "interpolate"),
    AppSpec("lens_blur", "apps/lens_blur/lens_blur_generator.cpp", "lens_blur"),
    AppSpec(
        "local_laplacian",
        "apps/local_laplacian/local_laplacian_generator.cpp",
        "local_laplacian",
    ),
    AppSpec("max_filter", "apps/max_filter/max_filter_generator.cpp", "max_filter"),
    AppSpec("nl_means", "apps/nl_means/nl_means_generator.cpp", "nl_means"),
    AppSpec(
        "resnet_50",
        "apps/resnet_50/Resnet50Generator.cpp",
        "resnet50",
        has_gpu_manual=False,
    ),
    AppSpec(
        "simple_blur",
        "apps/linear_blur/simple_blur_generator.cpp",
        "simple_blur",
        extra_params=(
            "input.type=float32",
            "input.dim=3",
            "output.type=float32",
            "output.dim=3",
        ),
        rungen_args=(
            "--output_extents=[1536,2560,4]",
            "input=zero:[1536,2560,4]",
            "width=1536",
            "height=2560",
        ),
        cpu_only_manual=True,
    ),
    AppSpec(
        "stencil_chain",
        "apps/stencil_chain/stencil_chain_generator.cpp",
        "stencil_chain",
    ),
    AppSpec("unsharp", "apps/unsharp/unsharp_generator.cpp", "unsharp"),
)

FACTS_SUFFIX = "_facts"


def facts_variants(app: AppSpec, mode: str) -> list[tuple[str, str | None]]:
    """(suffix, interface_facts value) builds per scheduler for `app` under `--interface-facts`.

    `both` builds facts-off under the plain scheduler name and facts-on under
    `<scheduler>_facts`; apps without the GeneratorParam always get one plain build.
    """
    if not app.has_interface_facts or mode == "auto":
        return [("", None)]
    if mode == "both":
        return [("", "off"), (FACTS_SUFFIX, "on")]
    return [("", mode)]


def variant_params(app: AppSpec, facts: str | None) -> str:
    params = list(app.extra_params)
    if facts is not None:
        params.append(f"interface_facts={facts}")
    return " ".join(params)


PLUGIN_VARIANT_PREFIX = "pgas@"
REPLICA_SEP = "~"


def split_replica(sched: str) -> tuple[str, int]:
    """Splits `<scheduler>~<k>`, the k-th independent tuning of `<scheduler>`
    (`--tune-repeats`), into `(<scheduler>, k)`; other names are replica 1."""
    base, sep, k = sched.rpartition(REPLICA_SEP)
    if sep and k.isdigit() and int(k) >= 2:
        return base, int(k)
    return sched, 1


@dataclass(frozen=True)
class PluginVariant:
    """A `pgas@[label=]<plugin path>` scheduler: PGAS loaded from a specific plugin binary."""

    key: str  # `pgas@<label>` (plus `~<k>` for a tuning replica), used in reports
    ident: str  # CMake-safe identifier
    plugin: pathlib.Path
    plugin_ident: str  # CMake identifier of the imported plugin, shared by replicas
    replica: int = 1


def parse_plugin_variant(spec: str) -> PluginVariant | None:
    """Parses `pgas@<path>` or `pgas@<label>=<path>`; returns None for other schedulers.

    Several variants (e.g. a before and an after build of the plugin) are compiled side by
    side and launched in the same balanced ABBA rounds, so their comparison is paired. Each
    plugin finds its own `halide_profile_guided_worker` next to it, and the schedule cache key
    includes the plugin binary's hash, so variants never replay each other's schedules.
    """
    if not spec.startswith(PLUGIN_VARIANT_PREFIX):
        return None
    spec, replica = split_replica(spec)
    rest = spec[len(PLUGIN_VARIANT_PREFIX) :]
    label, sep, path = rest.partition("=")
    if not sep:
        path = rest
        label = hashlib.sha256(
            str(pathlib.Path(path).resolve()).encode("utf-8")
        ).hexdigest()[:8]
    plugin = pathlib.Path(path).expanduser().resolve()
    if not re.fullmatch(r"[A-Za-z0-9_]+", label):
        raise ValueError(f"plugin variant label must match [A-Za-z0-9_]+: {spec!r}")
    if not plugin.is_file():
        raise ValueError(f"plugin variant {spec!r}: no such file {plugin}")
    rep_key = f"{REPLICA_SEP}{replica}" if replica > 1 else ""
    rep_ident = f"_r{replica}" if replica > 1 else ""
    return PluginVariant(
        key=f"{PLUGIN_VARIANT_PREFIX}{label}{rep_key}",
        ident=f"pgas_at_{label}{rep_ident}",
        plugin=plugin,
        plugin_ident=f"pgas_at_{label}",
        replica=replica,
    )


def scheduler_ident(sched: str) -> str:
    """CMake-safe identifier for a scheduler name (plugin variants contain `@`)."""
    variant = parse_plugin_variant(sched)
    if variant is not None:
        return variant.ident
    base, replica = split_replica(sched)
    return f"{base}_r{replica}" if replica > 1 else base


def scheduler_key(sched: str) -> str:
    """Name a scheduler is reported under (`pgas@<label>` for plugin variants)."""
    variant = parse_plugin_variant(sched)
    return variant.key if variant is not None else sched


def is_pgas_family(sched: str) -> bool:
    base, _ = split_replica(sched)
    return base == "pgas" or base.startswith(PLUGIN_VARIANT_PREFIX)


def ab_group(key: str) -> tuple[str, int]:
    """The PGAS A/B group a measured scheduler key belongs to (tuning replicas of one
    scheduler share a group), and its replica index."""
    core = key.removesuffix(FACTS_SUFFIX)
    base, replica = split_replica(core)
    return base + key[len(core) :], replica


@dataclass
class AppEvalRow:
    app: str
    manual_ms: float | None = None
    mullapudi_ms: float | None = None
    li2018_ms: float | None = None
    adams2019_ms: float | None = None
    anderson2021_ms: float | None = None
    pytorch_ms: float | None = None
    pgas_ms: float | None = None
    pgas_cold_tune_s: float | None = None
    pgas_warm_tune_ms: float | None = None
    speedup_vs_manual: float | None = None
    speedup_vs_mullapudi: float | None = None
    speedup_vs_li2018: float | None = None
    speedup_vs_adams2019: float | None = None
    speedup_vs_anderson2021: float | None = None
    speedup_vs_pytorch: float | None = None
    # Min/max of the per-round paired manual/pgas ratios (the noise band of speedup_vs_manual).
    speedup_vs_manual_min: float | None = None
    speedup_vs_manual_max: float | None = None
    # `--interface-facts both`: per scheduler, median paired (facts off / facts on) time ratio
    # (> 1 means the facts make that scheduler's code faster), and PGAS vs manual with facts on.
    facts_effect: dict[str, float] = field(default_factory=dict)
    speedup_vs_manual_facts: float | None = None
    # PGAS A/B: per PGAS-family scheduler other than the first, the median paired time ratio
    # (first / this; > 1 means this variant is faster) and its min/max over rounds.
    pgas_ab: dict[str, tuple[float, float, float]] = field(default_factory=dict)
    # Median time per PGAS A/B group: the median over its tuning replicas of each replica's median.
    pgas_tuned_ms: dict[str, float] = field(default_factory=dict)
    pgas_variant_cold_tune_s: dict[str, float] = field(default_factory=dict)
    samples_ms: dict[str, list[float]] = field(default_factory=dict)
    # `--quiet-max-busy`: whole-machine CPU busy % observed right before each launch.
    launch_busy_pct: dict[str, list[float]] = field(default_factory=dict)
    # `--verify`: per-scheduler numerical verification metrics against the reference binary.
    verify_results: dict[str, dict[str, object]] = field(default_factory=dict)
    verify_summary: str = "skip"
    status: str = "pending"


RUNGEN_TIME_RE = re.compile(
    r"Benchmark for [^\s]+ produces best case of ([0-9.eE+-]+) sec"
)
PARSABLE_TIME_RE = re.compile(
    r"^([^\s]+)\s+([0-9.eE+-]+)\s+([0-9.eE+-]+)", re.MULTILINE
)


def parse_rungen_seconds(output: str) -> float | None:
    match = RUNGEN_TIME_RE.search(output)
    if match:
        return float(match.group(1))
    pmatch = PARSABLE_TIME_RE.search(output)
    if pmatch:
        return float(pmatch.group(2))
    return None


DESCRIBE_ARG_RE = re.compile(
    r'^\s*(Input|Output)\s+"([^"]+)"\s+is of type\s+Buffer<([^>]+)>\s+with\s+(\d+)\s+dimensions',
    re.MULTILINE,
)
VERBOSE_INPUT_SHAPE_RE = re.compile(
    r"Input\s+([^\s:]+)(?::\s+(?:Updated\s+)?Shape is|\s+has a bounds-query shape of)\s+\[((?:\[-?\d+,\d+,\d+\],?\s*)+)\]"
)
SHAPE_DIM_RE = re.compile(r"\[(-?\d+),(\d+),(\d+)\]")

_NPY_ARRAY_TYPECODES: dict[str, str] = {
    "<f4": "f",
    "<f8": "d",
    "|i1": "b",
    "<i1": "b",
    "|u1": "B",
    "<u1": "B",
    "<i2": "h",
    "<u2": "H",
    "<i4": "i",
    "<u4": "I",
    "<i8": "q",
    "<u8": "Q",
}


def read_npy_buffer(path: pathlib.Path) -> tuple[tuple[int, ...], str, object]:
    """Reads a NumPy `.npy` file (v1.0/v2.0). Uses `numpy` if installed, else stdlib `array`."""
    try:
        import numpy as np  # type: ignore

        try:
            arr = np.load(path, allow_pickle=False)
            return tuple(int(d) for d in arr.shape), str(arr.dtype.str), arr
        except ValueError:
            pass
    except ImportError:
        np = None  # type: ignore

    data = path.read_bytes()
    if not data.startswith(b"\x93NUMPY"):
        raise ValueError(f"Not a valid .npy file: {path}")
    major = data[6]
    if major == 1:
        hdr_len = struct.unpack_from("<H", data, 8)[0]
        hdr_start = 10
    elif major == 2:
        hdr_len = struct.unpack_from("<I", data, 8)[0]
        hdr_start = 12
    else:
        raise ValueError(f"Unsupported .npy version {major}: {path}")
    hdr = ast.literal_eval(
        data[hdr_start : hdr_start + hdr_len].decode("latin1").strip()
    )
    descr = str(hdr["descr"])
    shape = tuple(int(d) for d in hdr["shape"])
    if np is not None:
        order = "F" if hdr.get("fortran_order") else "C"
        arr = np.frombuffer(
            memoryview(data)[hdr_start + hdr_len :], dtype=np.dtype(descr)
        ).reshape(shape, order=order)
        return shape, descr, arr
    payload = data[hdr_start + hdr_len :]
    if descr == "<f2":
        n_elem = len(payload) // 2
        vals = struct.unpack(f"<{n_elem}e", payload)
        return shape, descr, vals
    tc = _NPY_ARRAY_TYPECODES.get(descr)
    if tc is None:
        raise ValueError(f"Unsupported .npy dtype '{descr}' in {path}")
    arr = array.array(tc)
    arr.frombytes(payload)
    if sys.byteorder == "big" and arr.itemsize > 1:
        arr.byteswap()
    return shape, descr, arr


def write_npy_f32(path: pathlib.Path, shape: tuple[int, ...], values: bytes) -> None:
    """Writes a compact C-order `<f4` `.npy` v1.0 file matching Halide's `load_npy` shape order."""
    shape_str = (
        f"({shape[0]},)"
        if len(shape) == 1
        else "(" + ",".join(str(d) for d in shape) + ")"
    )
    hdr_dict = f"{{'descr': '<f4', 'fortran_order': False, 'shape': {shape_str}}}\n"
    hdr_bytes = hdr_dict.encode("latin1")
    unpadded = 10 + len(hdr_bytes)
    pad = ((unpadded + 63) // 64) * 64 - unpadded
    hdr_bytes = hdr_bytes[:-1] + (b" " * pad) + b"\n"
    with path.open("wb") as f:
        f.write(b"\x93NUMPY\x01\x00")
        f.write(struct.pack("<H", len(hdr_bytes)))
        f.write(hdr_bytes)
        f.write(values)


def is_buffer_all_finite(descr: str, data: object) -> bool:
    if "f" not in descr:
        return True
    try:
        import numpy as np  # type: ignore

        if isinstance(data, np.ndarray):
            return bool(np.all(np.isfinite(data)))
    except ImportError:
        pass
    return all(math.isfinite(float(v)) for v in data)  # type: ignore[arg-type]


def compare_npy_buffers(
    ref_path: pathlib.Path,
    cand_path: pathlib.Path,
    rtol: float,
    atol: float,
    int_atol: int,
) -> dict[str, object]:
    """Element-wise numerical comparison of `cand_path` against `ref_path`."""
    r_shape, r_descr, r_data = read_npy_buffer(ref_path)
    c_shape, c_descr, c_data = read_npy_buffer(cand_path)
    if r_shape != c_shape or r_descr != c_descr:
        return {
            "ok": False,
            "max_abs": float("inf"),
            "max_rel": float("inf"),
            "detail": f"shape/dtype mismatch: ref={r_shape}/{r_descr} cand={c_shape}/{c_descr}",
        }
    is_float = "f" in r_descr
    try:
        import numpy as np  # type: ignore

        if isinstance(r_data, np.ndarray) and isinstance(c_data, np.ndarray):
            rf = r_data.astype(np.float64, copy=False)
            cf = c_data.astype(np.float64, copy=False)
            if is_float:
                if not np.all(np.isfinite(cf)):
                    return {
                        "ok": False,
                        "max_abs": float("inf"),
                        "max_rel": float("inf"),
                        "detail": "non-finite values (NaN/Inf) in candidate output",
                    }
                diff = np.abs(cf - rf)
                max_abs = float(diff.max()) if diff.size else 0.0
                denom = np.maximum(np.abs(rf), 1e-12)
                max_rel = float((diff / denom).max()) if diff.size else 0.0
                ok = bool(np.all(diff <= (atol + rtol * np.abs(rf))))
            else:
                diff = np.abs(cf - rf)
                max_abs = float(diff.max()) if diff.size else 0.0
                max_rel = 0.0
                ok = max_abs <= float(int_atol) or (
                    diff.size > 0
                    and max_abs <= float(int_atol + 1)
                    and float((diff > float(int_atol)).mean()) <= 1e-4
                )
            return {
                "ok": ok,
                "max_abs": max_abs,
                "max_rel": max_rel,
                "detail": "ok"
                if ok
                else f"max_abs={max_abs:.3e} max_rel={max_rel:.3e}",
            }
    except ImportError:
        pass

    max_abs = 0.0
    max_rel = 0.0
    ok = True
    for rv, cv in zip(r_data, c_data):  # type: ignore[arg-type]
        rf_v = float(rv)
        cf_v = float(cv)
        if is_float and not math.isfinite(cf_v):
            return {
                "ok": False,
                "max_abs": float("inf"),
                "max_rel": float("inf"),
                "detail": "non-finite values (NaN/Inf) in candidate output",
            }
        d = abs(cf_v - rf_v)
        if d > max_abs:
            max_abs = d
        if is_float:
            rel = d / max(abs(rf_v), 1e-12)
            if rel > max_rel:
                max_rel = rel
            if d > atol + rtol * abs(rf_v):
                ok = False
        elif d > int_atol:
            ok = False
    return {
        "ok": ok,
        "max_abs": max_abs,
        "max_rel": max_rel,
        "detail": "ok" if ok else f"max_abs={max_abs:.3e} max_rel={max_rel:.3e}",
    }


def describe_rungen_buffers(
    bin_path: pathlib.Path, env: dict[str, str]
) -> tuple[list[tuple[str, str, int]], list[tuple[str, str, int]]]:
    """Parses `(inputs, outputs)` buffer metadata from `<rungen> --describe`."""
    proc = subprocess.run(
        [str(bin_path), "--describe"],
        env=env,
        capture_output=True,
        text=True,
        timeout=30.0,
        check=False,
    )
    if proc.returncode != 0:
        return [], []
    inputs: list[tuple[str, str, int]] = []
    outputs: list[tuple[str, str, int]] = []
    for kind, name, dtype, ndims in DESCRIBE_ARG_RE.findall(
        proc.stdout + "\n" + proc.stderr
    ):
        entry = (name, dtype, int(ndims))
        if kind == "Input":
            inputs.append(entry)
        else:
            outputs.append(entry)
    return inputs, outputs


def build_verify_input_args(
    app: AppSpec,
    seed: int,
    explicit_input_files: dict[str, pathlib.Path] | None = None,
    rel_to: pathlib.Path | None = None,
) -> list[str]:
    """Builds deterministic RunGen input/extent flags for numerical verification."""
    args_out: list[str] = []
    has_output_extents = False
    for tok in app.rungen_args:
        if tok.startswith("--output_extents="):
            has_output_extents = True
            args_out.append(tok)
        elif "=" in tok and not tok.startswith("--"):
            name, val = tok.split("=", 1)
            if explicit_input_files and name in explicit_input_files:
                continue
            if val.startswith("zero:"):
                args_out.append(f"{name}=random:{seed}:{val[len('zero:') :]}")
            else:
                args_out.append(tok)
        else:
            args_out.append(tok)
    if not has_output_extents:
        args_out.append("--output_extents=estimate")
    args_out.append(f"--default_input_buffers=random:{seed}:estimate_then_auto")
    args_out.append("--default_input_scalars=estimate,default")
    if explicit_input_files:
        for name, fpath in explicit_input_files.items():
            shown = (
                fpath.relative_to(rel_to).as_posix()
                if rel_to is not None
                else fpath.as_posix()
            )
            args_out.append(f"{name}={shown}")
    return args_out


def generate_bounded_signed_inputs(
    verbose_log: str,
    input_meta: list[tuple[str, str, int]],
    in_dir: pathlib.Path,
    seed: int,
) -> dict[str, pathlib.Path]:
    """Generates bounded signed zero-mean `.npy` inputs for float32 buffers when RunGen's
    default `[0, 1]` uniform random inputs cause deep pipelines (e.g. ResNet-50 softmax) to
    overflow `exp()` to `NaN`/`Inf`."""
    in_dir.mkdir(parents=True, exist_ok=True)
    shapes: dict[str, tuple[int, ...]] = {}
    for name, dims_str in VERBOSE_INPUT_SHAPE_RE.findall(verbose_log):
        exts = tuple(int(m[1]) for m in SHAPE_DIM_RE.findall(dims_str))
        if exts:
            shapes[name] = exts
    dtype_by_name = {name: dtype for name, dtype, _ in input_meta}

    try:
        import numpy as np  # type: ignore

        rng_np = np.random.default_rng(seed)
    except ImportError:
        np = None  # type: ignore
        rng_np = None
    rng_py = random.Random(seed)

    files: dict[str, pathlib.Path] = {}
    for name, shape in shapes.items():
        if dtype_by_name.get(name) != "float32":
            continue
        lname = name.lower()
        n_elem = 1
        for d in shape:
            n_elem *= d
        if any(k in lname for k in ("sig", "var", "std")):
            lo, hi = 0.5, 1.5
        elif any(k in lname for k in ("weight", "filter", "kernel")):
            fan_in = max(1, n_elem // max(1, shape[0]))
            bound = min(0.25, 1.0 / math.sqrt(float(fan_in)))
            lo, hi = -bound, bound
        elif any(k in lname for k in ("gamma", "beta", "bias", "mu")):
            lo, hi = -0.25, 0.25
        else:
            lo, hi = -1.0, 1.0
        fpath = in_dir / f"{name}.npy"
        if np is not None and rng_np is not None:
            arr = rng_np.uniform(lo, hi, size=n_elem).astype("<f4")
            raw = arr.tobytes()
        else:
            raw = array.array(
                "f", (rng_py.uniform(lo, hi) for _ in range(n_elem))
            ).tobytes()
        write_npy_f32(fpath, shape, raw)
        files[name] = fpath
    return files


def run_rungen_verify_once(
    bin_path: pathlib.Path,
    input_args: list[str],
    output_paths: dict[str, pathlib.Path],
    env: dict[str, str],
    verbose: bool = False,
    cwd: pathlib.Path | None = None,
) -> tuple[bool, str]:
    cmd = [str(bin_path)]
    if verbose:
        cmd.append("--verbose")
    cmd.extend(input_args)
    for out_name, out_path in output_paths.items():
        cmd.append(f"{out_name}={out_path.as_posix()}")
    try:
        proc = subprocess.run(
            cmd,
            env=env,
            cwd=str(cwd) if cwd is not None else None,
            capture_output=True,
            text=True,
            timeout=120.0,
            check=False,
        )
    except subprocess.TimeoutExpired:
        return False, "verification run timed out"
    combined = proc.stdout + "\n" + proc.stderr
    if proc.returncode != 0:
        return False, combined.strip()[-400:]
    for out_path in output_paths.values():
        if not out_path.exists():
            return False, f"expected output file not written: {out_path.name}"
    return True, combined


def verify_app_outputs(
    app: AppSpec,
    ref_bin: pathlib.Path,
    cand_bins: dict[str, pathlib.Path],
    verify_dir: pathlib.Path,
    env: dict[str, str],
    seed: int,
    rtol: float,
    atol: float,
    int_atol: int,
) -> dict[str, dict[str, object]]:
    """Verifies every candidate binary in `cand_bins` against `ref_bin` on deterministic inputs."""
    inputs, outputs = describe_rungen_buffers(ref_bin, env)
    if not outputs:
        return {
            sched: {"ok": False, "detail": "failed to parse outputs from --describe"}
            for sched in cand_bins
        }
    app_dir = verify_dir / app.name
    app_dir.mkdir(parents=True, exist_ok=True)
    ref_outs = {name: app_dir / f"ref_{name}.npy" for name, _, _ in outputs}
    in_args = build_verify_input_args(app, seed)
    ok_ref, ref_log = run_rungen_verify_once(
        ref_bin, in_args, ref_outs, env, verbose=True
    )
    if not ok_ref:
        return {
            sched: {"ok": False, "detail": f"reference run failed: {ref_log}"}
            for sched in cand_bins
        }

    # If the reference itself produces NaN/Inf on `[0, 1]` uniform random inputs (e.g.
    # ResNet-50 softmax overflowing `exp()` on all-positive weights), switch to bounded
    # signed zero-mean `.npy` inputs so verification exercises finite, non-trivial outputs.
    ref_all_finite = True
    for p in ref_outs.values():
        _, descr, data = read_npy_buffer(p)
        if not is_buffer_all_finite(descr, data):
            ref_all_finite = False
            break
    verify_cwd: pathlib.Path | None = None
    if not ref_all_finite:
        in_dir = app_dir / "inputs"
        bounded_files = generate_bounded_signed_inputs(ref_log, inputs, in_dir, seed)
        if bounded_files:
            verify_cwd = in_dir
            in_args = build_verify_input_args(
                app, seed, bounded_files, rel_to=verify_cwd
            )
            ok_ref, ref_log = run_rungen_verify_once(
                ref_bin, in_args, ref_outs, env, verbose=False, cwd=verify_cwd
            )
            if not ok_ref:
                return {
                    sched: {
                        "ok": False,
                        "detail": f"bounded reference run failed: {ref_log}",
                    }
                    for sched in cand_bins
                }
            for p in ref_outs.values():
                _, descr, data = read_npy_buffer(p)
                if not is_buffer_all_finite(descr, data):
                    return {
                        sched: {
                            "ok": False,
                            "detail": "reference output remained non-finite even on bounded inputs",
                        }
                        for sched in cand_bins
                    }

    ref_shape_single: tuple[int, ...] | None = None
    if len(ref_outs) == 1 and "--output_extents=estimate" in in_args:
        ref_shape_single, _, _ = read_npy_buffer(next(iter(ref_outs.values())))

    results: dict[str, dict[str, object]] = {}
    for sched, cbin in cand_bins.items():
        if cbin == ref_bin:
            results[sched] = {
                "ok": True,
                "max_abs": 0.0,
                "max_rel": 0.0,
                "detail": "reference",
            }
            continue
        safe_s = re.sub(r"[^A-Za-z0-9_]", "_", sched)
        cand_outs = {name: app_dir / f"{safe_s}_{name}.npy" for name, _, _ in outputs}
        ok_c, clog = run_rungen_verify_once(
            cbin, in_args, cand_outs, env, cwd=verify_cwd
        )
        if not ok_c:
            results[sched] = {"ok": False, "detail": f"run failed: {clog}"}
            continue
        worst_abs = 0.0
        worst_rel = 0.0
        all_ok = True
        fail_detail = "ok"
        for name in ref_outs:
            cmp_res = compare_npy_buffers(
                ref_outs[name], cand_outs[name], rtol=rtol, atol=atol, int_atol=int_atol
            )
            if (
                not cmp_res["ok"]
                and ref_shape_single
                and str(cmp_res.get("detail", "")).startswith("shape/dtype mismatch:")
            ):
                ext_arg = (
                    f"--output_extents=[{','.join(str(d) for d in ref_shape_single)}]"
                )
                retry_args = [
                    ext_arg if a == "--output_extents=estimate" else a for a in in_args
                ]
                ok_r, _ = run_rungen_verify_once(
                    cbin, retry_args, cand_outs, env, cwd=verify_cwd
                )
                if ok_r:
                    cmp_res = compare_npy_buffers(
                        ref_outs[name],
                        cand_outs[name],
                        rtol=rtol,
                        atol=atol,
                        int_atol=int_atol,
                    )
            worst_abs = max(worst_abs, float(cmp_res.get("max_abs", 0.0)))
            worst_rel = max(worst_rel, float(cmp_res.get("max_rel", 0.0)))
            if not cmp_res["ok"]:
                all_ok = False
                fail_detail = f"{name}: {cmp_res['detail']}"
                break
        results[sched] = {
            "ok": all_ok,
            "max_abs": worst_abs,
            "max_rel": worst_rel,
            "detail": "ok" if all_ok else fail_detail,
        }
        for p in cand_outs.values():
            p.unlink(missing_ok=True)
    for p in ref_outs.values():
        p.unlink(missing_ok=True)
    return results


def pytorch_device_for_target(target: str) -> str:
    if "cuda" in target:
        return "cuda"
    if "metal" in target:
        return "mps"
    return "cpu"


def resolve_pytorch_prefix(pytorch_python: pathlib.Path | None) -> list[str]:
    if pytorch_python is not None:
        return [str(pytorch_python)]
    probe = subprocess.run(
        [sys.executable, "-c", "import torch, torchvision"],
        capture_output=True,
        check=False,
    )
    if probe.returncode == 0:
        return [sys.executable]
    uv = shutil.which("uv")
    if uv is not None:
        return [uv, "run", "--with", "torch", "--with", "torchvision", "python3"]
    return [sys.executable]


def generate_eval_cmakelists(
    apps: list[AppSpec],
    schedulers: list[str],
    budget_sec: float,
    num_candidates: int,
    cache_dir: pathlib.Path,
    rungen_src: pathlib.Path,
    config_path: pathlib.Path | None = None,
    facts_mode: str = "auto",
    hw_profile_path: pathlib.Path | None = None,
    is_gpu_target: bool = False,
    verify: bool = True,
) -> str:
    adams_weights = (
        REPO_ROOT / "src/autoschedulers/adams2019/baseline.weights"
    ).as_posix()
    anderson_weights = (
        REPO_ROOT / "src/autoschedulers/anderson2021/baseline.weights"
    ).as_posix()
    cache_posix = cache_dir.as_posix()
    rungen_posix = rungen_src.as_posix()
    cfg_clause = (
        f'"autoscheduler.config={config_path.resolve().as_posix()}" '
        if config_path is not None
        else ""
    )
    if hw_profile_path is not None:
        cfg_clause += (
            f'"autoscheduler.hw_profile={hw_profile_path.resolve().as_posix()}" '
        )

    lines = [
        "cmake_minimum_required(VERSION 3.28)",
        "project(pgas_apps_eval LANGUAGES CXX)",
        "set(CMAKE_CXX_STANDARD 17)",
        "set(CMAKE_CXX_STANDARD_REQUIRED YES)",
        "set(CMAKE_CXX_EXTENSIONS NO)",
        "find_package(Halide REQUIRED)",
        "find_package(HalideAutoschedulers REQUIRED)",
        f'add_library(eval_rungen_main OBJECT "{rungen_posix}")',
        "target_compile_definitions(eval_rungen_main PRIVATE HALIDE_NO_JPEG HALIDE_NO_PNG)",
        "target_link_libraries(eval_rungen_main PRIVATE Halide::Tools Halide::ImageIO Halide::Runtime)",
        "",
    ]

    for sched in schedulers:
        variant = parse_plugin_variant(sched)
        if variant is not None and variant.replica == 1:
            lines.extend(
                [
                    f"add_library({variant.plugin_ident}_plugin MODULE IMPORTED)",
                    f'set_target_properties({variant.plugin_ident}_plugin PROPERTIES IMPORTED_LOCATION "{variant.plugin.as_posix()}")',
                ]
            )
    lines.append("")

    for app in apps:
        src_posix = (REPO_ROOT / app.generator_source).as_posix()
        link_clause = "LINK_LIBRARIES Halide::Tools" if app.needs_tools_link else ""
        lines.append(
            f'add_halide_generator({app.name}_gen.generator SOURCES "{src_posix}" {link_clause})'
        )
        builds = [
            (
                sched,
                f"{app.name}_{scheduler_ident(sched)}{suffix}",
                variant_params(app, facts),
            )
            for sched in schedulers
            if sched != "pytorch"
            and not (sched == "manual" and is_gpu_target and not app.has_gpu_manual)
            for suffix, facts in facts_variants(app, facts_mode)
        ]
        for sched, lib_name, extra_str in builds:
            reg_var = f"{lib_name}_REG"
            if sched == "manual":
                lines.extend(
                    [
                        f"add_halide_library({lib_name} FROM {app.name}_gen.generator",
                        f"    GENERATOR {app.generator_name}",
                        f"    PARAMS {extra_str}" if extra_str else "",
                        f"    REGISTRATION {reg_var}",
                        ")",
                    ]
                )
            elif sched == "mullapudi2016":
                lines.extend(
                    [
                        f"add_halide_library({lib_name} FROM {app.name}_gen.generator",
                        f"    GENERATOR {app.generator_name}",
                        "    AUTOSCHEDULER Halide::Mullapudi2016",
                        f"    PARAMS {extra_str}" if extra_str else "",
                        f"    REGISTRATION {reg_var}",
                        ")",
                    ]
                )
            elif sched == "li2018":
                lines.extend(
                    [
                        f"add_halide_library({lib_name} FROM {app.name}_gen.generator",
                        f"    GENERATOR {app.generator_name}",
                        "    AUTOSCHEDULER Halide::Li2018",
                        f"    PARAMS {extra_str}" if extra_str else "",
                        f"    REGISTRATION {reg_var}",
                        ")",
                    ]
                )
            elif sched == "adams2019":
                lines.extend(
                    [
                        f"add_halide_library({lib_name} FROM {app.name}_gen.generator",
                        f"    GENERATOR {app.generator_name}",
                        "    AUTOSCHEDULER Halide::Adams2019",
                        f'    PARAMS "autoscheduler.weights_path={adams_weights}" autoscheduler.beam_size=8 {extra_str}',
                        f"    REGISTRATION {reg_var}",
                        ")",
                    ]
                )
            elif sched == "anderson2021":
                lines.extend(
                    [
                        f"add_halide_library({lib_name} FROM {app.name}_gen.generator",
                        f"    GENERATOR {app.generator_name}",
                        "    AUTOSCHEDULER Halide::Anderson2021",
                        f'    PARAMS "autoscheduler.weights_path={anderson_weights}" autoscheduler.beam_size=8 {extra_str}',
                        f"    REGISTRATION {reg_var}",
                        ")",
                    ]
                )
            elif is_pgas_family(sched):
                report_posix = f"{cache_posix}/{lib_name}.report.json"
                variant = parse_plugin_variant(sched)
                plugin_clause = (
                    f"    AUTOSCHEDULER ProfileGuided PLUGINS {variant.plugin_ident}_plugin"
                    if variant is not None
                    else "    AUTOSCHEDULER Halide::ProfileGuided"
                )
                # Each tuning replica gets its own cache so it does not replay another's schedule.
                _, replica = split_replica(sched)
                sched_cache = (
                    f"{cache_posix}/r{replica}" if replica > 1 else cache_posix
                )
                lines.extend(
                    [
                        f"add_halide_library({lib_name} FROM {app.name}_gen.generator",
                        f"    GENERATOR {app.generator_name}",
                        plugin_clause,
                        f"    SCHEDULE {lib_name}_SCHED",
                        (
                            f"    PARAMS autoscheduler.budget_sec={budget_sec} "
                            f"autoscheduler.num_candidates={num_candidates} "
                            f"{cfg_clause}"
                            f'"autoscheduler.cache_dir={sched_cache}" '
                            f'"autoscheduler.report_out={report_posix}" {extra_str}'
                        ),
                        f"    REGISTRATION {reg_var}",
                        ")",
                    ]
                )
            lines.extend(
                [
                    f"add_executable({lib_name}_rungen ${{{reg_var}}} $<TARGET_OBJECTS:eval_rungen_main>)",
                    f"target_link_libraries({lib_name}_rungen PRIVATE {lib_name} Halide::Tools Halide::ImageIO)",
                    "",
                ]
            )
        has_manual_build = any(sched == "manual" for sched, _, _ in builds)
        if (
            verify
            and (not has_manual_build or (is_gpu_target and not app.gpu_only))
            and (not app.gpu_only or is_gpu_target)
        ):
            ref_lib = f"{app.name}_verify_ref"
            ref_reg = f"{ref_lib}_REG"
            ref_extra = " ".join(app.extra_params)
            ref_target_clause = "    TARGETS host" if not app.gpu_only else ""
            lines.extend(
                [
                    f"add_halide_library({ref_lib} FROM {app.name}_gen.generator",
                    f"    GENERATOR {app.generator_name}",
                    ref_target_clause,
                    f"    PARAMS {ref_extra}" if ref_extra else "",
                    f"    REGISTRATION {ref_reg}",
                    ")",
                    f"add_executable({ref_lib}_rungen ${{{ref_reg}}} $<TARGET_OBJECTS:eval_rungen_main>)",
                    f"target_link_libraries({ref_lib}_rungen PRIVATE {ref_lib} Halide::Tools Halide::ImageIO)",
                    "",
                ]
            )

    return "\n".join(line for line in lines if line is not None) + "\n"


def geomean(values: list[float]) -> float | None:
    valid = [v for v in values if v > 0.0]
    if not valid:
        return None
    return math.exp(sum(math.log(v) for v in valid) / len(valid))


def system_busy_percent() -> float:
    """Whole-machine CPU busy percentage, sampled over about a second."""
    if sys.platform == "win32":
        out = subprocess.run(
            [
                "powershell",
                "-NoProfile",
                "-Command",
                "(Get-Counter '\\Processor(_Total)\\% Processor Time' -SampleInterval 1 "
                "-MaxSamples 1).CounterSamples[0].CookedValue",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        try:
            return float(out.stdout.strip())
        except ValueError:
            return 0.0
    time.sleep(1.0)
    return 100.0 * os.getloadavg()[0] / (os.cpu_count() or 1)


def wait_for_quiet(max_busy_pct: float, timeout_sec: float) -> float:
    """Waits until the machine is at most `max_busy_pct` busy (other processes, e.g. concurrent
    benchmarks, distort timings) or `timeout_sec` passes; returns the last observed busy %."""
    deadline = time.monotonic() + timeout_sec
    busy = system_busy_percent()
    while busy > max_busy_pct and time.monotonic() < deadline:
        time.sleep(2.0)
        busy = system_busy_percent()
    return busy


def balanced_launch_order(names: list[str], repeats: int) -> list[tuple[int, str]]:
    """Returns (round, name) launches alternating forward and reverse order per round
    (A B | B A | A B | B A ...): with an even `repeats`, every name's mean launch position is
    identical, so linear drift cancels out of comparisons between names."""
    order: list[tuple[int, str]] = []
    for r in range(repeats):
        order.extend((r, name) for name in (names if r % 2 == 0 else reversed(names)))
    return order


def paired_ratios(num: dict[int, float], den: dict[int, float]) -> list[float]:
    """Per-round ratios num[r] / den[r] over rounds where both launches succeeded."""
    return [num[r] / den[r] for r in sorted(num) if r in den and den[r] > 0.0]


def format_markdown_report(
    rows: list[AppEvalRow], schedulers: list[str], tune_repeats: int = 1
) -> str:
    has_anderson = "anderson2021" in schedulers
    has_pytorch = "pytorch" in schedulers
    has_verify = any(r.verify_summary != "skip" for r in rows)
    pt_hdr = " PyTorch (ms) |" if has_pytorch else ""
    pt_sep = " ---: |" if has_pytorch else ""
    pt_vs_hdr = " PGAS vs PyTorch |" if has_pytorch else ""
    pt_vs_sep = " ---: |" if has_pytorch else ""
    ver_hdr = " Verify |" if has_verify else ""
    ver_sep = " :--- |" if has_verify else ""
    if has_anderson:
        out = [
            "# PGAS `apps/` GPU Evaluation Scorecard",
            "",
            f"| App | Manual (ms) | Li2018 (ms) | Anderson2021 (ms) |{pt_hdr} PGAS (ms) | PGAS vs Manual | PGAS vs Li2018 | PGAS vs Anderson2021 |{pt_vs_hdr} Cold Tune (s) | Warm Hit (ms) |{ver_hdr} Status |",
            f"| :--- | ---: | ---: | ---: |{pt_sep} ---: | ---: | ---: | ---: |{pt_vs_sep} ---: | ---: |{ver_sep} :--- |",
        ]
    else:
        out = [
            "# PGAS `apps/` Evaluation Scorecard",
            "",
            f"| App | Manual (ms) | Mullapudi2016 (ms) | Li2018 (ms) | Adams2019 (ms) |{pt_hdr} PGAS (ms) | PGAS vs Manual | PGAS vs Mullapudi | PGAS vs Li2018 | PGAS vs Adams2019 |{pt_vs_hdr} Cold Tune (s) | Warm Hit (ms) |{ver_hdr} Status |",
            f"| :--- | ---: | ---: | ---: | ---: |{pt_sep} ---: | ---: | ---: | ---: | ---: |{pt_vs_sep} ---: | ---: |{ver_sep} :--- |",
        ]

    manual_speedups: list[float] = []
    mullapudi_speedups: list[float] = []
    li2018_speedups: list[float] = []
    adams_speedups: list[float] = []
    anderson_speedups: list[float] = []
    pytorch_speedups: list[float] = []

    def fmt(val: float | None, spec: str = ".3f", suffix: str = "") -> str:
        return f"{val:{spec}}{suffix}" if val is not None else "N/A"

    def vs_manual(r: AppEvalRow) -> str:
        cell = fmt(r.speedup_vs_manual, ".2f", "x")
        if (
            r.speedup_vs_manual_min is not None
            and r.speedup_vs_manual_max is not None
            and (r.speedup_vs_manual_max > r.speedup_vs_manual_min)
        ):
            cell += f" ({r.speedup_vs_manual_min:.2f}-{r.speedup_vs_manual_max:.2f})"
        return cell

    for r in rows:
        if r.speedup_vs_manual is not None:
            manual_speedups.append(r.speedup_vs_manual)
        if r.speedup_vs_mullapudi is not None:
            mullapudi_speedups.append(r.speedup_vs_mullapudi)
        if r.speedup_vs_li2018 is not None:
            li2018_speedups.append(r.speedup_vs_li2018)
        if r.speedup_vs_adams2019 is not None:
            adams_speedups.append(r.speedup_vs_adams2019)
        if r.speedup_vs_anderson2021 is not None:
            anderson_speedups.append(r.speedup_vs_anderson2021)
        if r.speedup_vs_pytorch is not None:
            pytorch_speedups.append(r.speedup_vs_pytorch)
        pt_cell = f" {fmt(r.pytorch_ms)} |" if has_pytorch else ""
        pt_vs_cell = (
            f" {fmt(r.speedup_vs_pytorch, '.2f', 'x')} |" if has_pytorch else ""
        )
        ver_cell = f" {r.verify_summary} |" if has_verify else ""
        if has_anderson:
            out.append(
                f"| `{r.app}` | {fmt(r.manual_ms)} | {fmt(r.li2018_ms)} | "
                f"{fmt(r.anderson2021_ms)} |{pt_cell} {fmt(r.pgas_ms)} | "
                f"{vs_manual(r)} | "
                f"{fmt(r.speedup_vs_li2018, '.2f', 'x')} | "
                f"{fmt(r.speedup_vs_anderson2021, '.2f', 'x')} |{pt_vs_cell} "
                f"{fmt(r.pgas_cold_tune_s, '.2f')} | "
                f"{fmt(r.pgas_warm_tune_ms, '.1f')} |{ver_cell} {r.status} |"
            )
        else:
            out.append(
                f"| `{r.app}` | {fmt(r.manual_ms)} | {fmt(r.mullapudi_ms)} | "
                f"{fmt(r.li2018_ms)} | {fmt(r.adams2019_ms)} |{pt_cell} {fmt(r.pgas_ms)} | "
                f"{vs_manual(r)} | "
                f"{fmt(r.speedup_vs_mullapudi, '.2f', 'x')} | "
                f"{fmt(r.speedup_vs_li2018, '.2f', 'x')} | "
                f"{fmt(r.speedup_vs_adams2019, '.2f', 'x')} |{pt_vs_cell} "
                f"{fmt(r.pgas_cold_tune_s, '.2f')} | "
                f"{fmt(r.pgas_warm_tune_ms, '.1f')} |{ver_cell} {r.status} |"
            )

    gm_manual = geomean(manual_speedups)
    gm_mullapudi = geomean(mullapudi_speedups)
    gm_li2018 = geomean(li2018_speedups)
    gm_adams = geomean(adams_speedups)
    gm_anderson = geomean(anderson_speedups)
    gm_pytorch = geomean(pytorch_speedups)
    min_manual = min(manual_speedups) if manual_speedups else None
    wins_manual = sum(1 for s in manual_speedups if s >= 1.0)
    wins_mullapudi = sum(1 for s in mullapudi_speedups if s >= 1.0)
    wins_li2018 = sum(1 for s in li2018_speedups if s >= 1.0)
    wins_adams = sum(1 for s in adams_speedups if s >= 1.0)
    wins_anderson = sum(1 for s in anderson_speedups if s >= 1.0)
    wins_pytorch = sum(1 for s in pytorch_speedups if s >= 1.0)

    n_total = len(rows)
    ok_manual = sum(1 for r in rows if r.manual_ms is not None)
    ok_mullapudi = sum(1 for r in rows if r.mullapudi_ms is not None)
    ok_li2018 = sum(1 for r in rows if r.li2018_ms is not None)
    ok_adams = sum(1 for r in rows if r.adams2019_ms is not None)
    ok_anderson = sum(1 for r in rows if r.anderson2021_ms is not None)
    ok_pytorch = sum(1 for r in rows if r.pytorch_ms is not None)
    ok_pgas = sum(1 for r in rows if r.pgas_ms is not None)

    out.extend(
        [
            "",
            "## Summary Metrics",
            "",
            f"- **Evaluated Pipelines**: {n_total}",
        ]
    )
    pt_rel = f" | PyTorch {ok_pytorch}/{n_total}" if has_pytorch else ""
    if has_anderson:
        out.extend(
            [
                f"- **Pipeline Completion Reliability**: PGAS {ok_pgas}/{n_total} | Manual {ok_manual}/{n_total} | Li2018 {ok_li2018}/{n_total} | Anderson2021 {ok_anderson}/{n_total}{pt_rel}",
                f"- **GeoMean Speedup vs. Handwritten (`apps/`)**: {fmt(gm_manual, '.3f', 'x')} (Win/Tie: {wins_manual}/{len(manual_speedups)}, Worst-Case Tail: {fmt(min_manual, '.3f', 'x')})",
                f"- **GeoMean Speedup vs. `Li2018`**: {fmt(gm_li2018, '.3f', 'x')} (Win/Tie: {wins_li2018}/{len(li2018_speedups)})",
                f"- **GeoMean Speedup vs. `Anderson2021`**: {fmt(gm_anderson, '.3f', 'x')} (Win/Tie: {wins_anderson}/{len(anderson_speedups)})",
            ]
        )
    else:
        out.extend(
            [
                f"- **Pipeline Completion Reliability**: PGAS {ok_pgas}/{n_total} | Manual {ok_manual}/{n_total} | Mullapudi2016 {ok_mullapudi}/{n_total} | Li2018 {ok_li2018}/{n_total} | Adams2019 {ok_adams}/{n_total}{pt_rel}",
                f"- **GeoMean Speedup vs. Handwritten (`apps/`)**: {fmt(gm_manual, '.3f', 'x')} (Win/Tie: {wins_manual}/{len(manual_speedups)}, Worst-Case Tail: {fmt(min_manual, '.3f', 'x')})",
                f"- **GeoMean Speedup vs. `Mullapudi2016`**: {fmt(gm_mullapudi, '.3f', 'x')} (Win/Tie: {wins_mullapudi}/{len(mullapudi_speedups)})",
                f"- **GeoMean Speedup vs. `Li2018`**: {fmt(gm_li2018, '.3f', 'x')} (Win/Tie: {wins_li2018}/{len(li2018_speedups)})",
                f"- **GeoMean Speedup vs. `Adams2019`**: {fmt(gm_adams, '.3f', 'x')} (Win/Tie: {wins_adams}/{len(adams_speedups)})",
            ]
        )
    if has_pytorch:
        out.append(
            f"- **GeoMean Speedup vs. `PyTorch`**: {fmt(gm_pytorch, '.3f', 'x')} (Win/Tie: {wins_pytorch}/{len(pytorch_speedups)})"
        )
    out.append("")
    ab_rows = [r for r in rows if r.pgas_ab]
    if ab_rows:
        range_note = (
            f"range = min-max of the per-tuning ratios over {tune_repeats} independent tunings "
            "of each variant (search variance)"
            if tune_repeats > 1
            else "range = min-max over rounds"
        )
        out.extend(
            [
                "## PGAS A/B",
                "",
                "Ratio = median paired time ratio baseline / variant over the same ABBA rounds "
                f"(> 1: the variant is faster); {range_note}.",
                "",
                "| App | Comparison | Baseline (ms) | Variant (ms) | Ratio | Range |",
                "| :--- | :--- | ---: | ---: | ---: | ---: |",
            ]
        )
        ab_ratios: dict[str, list[float]] = {}
        for r in ab_rows:
            for label, (ratio, lo, hi) in r.pgas_ab.items():
                variant, _, baseline = label.partition(" vs ")
                out.append(
                    f"| `{r.app}` | {label} | "
                    f"{fmt(r.pgas_tuned_ms.get(baseline))} | "
                    f"{fmt(r.pgas_tuned_ms.get(variant))} | "
                    f"{ratio:.3f}x | {lo:.3f}-{hi:.3f} |"
                )
                ab_ratios.setdefault(label, []).append(ratio)
        out.append("")
        for label, ratios in ab_ratios.items():
            out.append(
                f"- **GeoMean {label}**: {fmt(geomean(ratios), '.3f', 'x')} "
                f"(variant faster on {sum(1 for x in ratios if x > 1.0)}/{len(ratios)})"
            )
        out.append("")
    facts_rows = [r for r in rows if r.facts_effect]
    if facts_rows:
        out.extend(
            [
                "## Interface Facts Effect",
                "",
                "Facts effect = median paired time ratio facts-off / facts-on (> 1: the facts help).",
                "",
                "| App | Scheduler | Facts Off (ms) | Facts On (ms) | Facts Effect | PGAS vs Manual (off) | PGAS vs Manual (on) |",
                "| :--- | :--- | ---: | ---: | ---: | ---: | ---: |",
            ]
        )
        for r in facts_rows:
            for sched, effect in r.facts_effect.items():
                off = r.samples_ms.get(sched)
                on = r.samples_ms.get(f"{sched}{FACTS_SUFFIX}")
                out.append(
                    f"| `{r.app}` | {sched} | "
                    f"{fmt(statistics.median(off) if off else None)} | "
                    f"{fmt(statistics.median(on) if on else None)} | "
                    f"{effect:.2f}x | {fmt(r.speedup_vs_manual, '.2f', 'x')} | "
                    f"{fmt(r.speedup_vs_manual_facts, '.2f', 'x')} |"
                )
        out.append("")
    return "\n".join(out)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--halide-install",
        type=pathlib.Path,
        required=True,
        help="Path to installed Halide CMake prefix (cmake --install <build> --prefix <dir>).",
    )
    parser.add_argument(
        "--work-dir",
        type=pathlib.Path,
        default=REPO_ROOT / "build_pgas_eval",
        help="Working build directory for apps evaluation.",
    )
    parser.add_argument(
        "--apps",
        type=str,
        default="all",
        help="Comma-separated list of app names, or 'all'.",
    )
    parser.add_argument(
        "--schedulers",
        type=str,
        default="manual,mullapudi2016,li2018,adams2019,pgas",
        help="Comma-separated schedulers to compare. `pgas@[label=]<plugin path>` adds PGAS "
        "loaded from that plugin binary (e.g. `pgas@before=old/libautoschedule_profileguided.so,"
        "pgas@after=new/libautoschedule_profileguided.so`); all variants run in the same "
        "balanced rounds and are compared to the first PGAS-family scheduler. Plugins must be "
        "built against the same Halide as --halide-install.",
    )
    parser.add_argument(
        "--target",
        type=str,
        default="host",
        help="Halide target string (e.g., 'host' or 'host-cuda-cuda_capability_80').",
    )
    parser.add_argument("--budget-sec", type=float, default=25.0)
    parser.add_argument(
        "--build-timeout",
        type=float,
        default=0.0,
        help="Per-scheduler build timeout in seconds (0 = max(120, budget_sec * 3)).",
    )
    parser.add_argument(
        "--pytorch-python",
        type=pathlib.Path,
        default=None,
        help="Python executable with torch/torchvision installed for the `pytorch` scheduler "
        "(default: current Python if torch is installed, else `uv run --with torch --with torchvision`).",
    )
    parser.add_argument("--num-candidates", type=int, default=12)
    parser.add_argument("--config", type=pathlib.Path, default=None)
    parser.add_argument(
        "--hw-profile",
        type=pathlib.Path,
        default=None,
        help="HardwareProfile JSON for PGAS (e.g. targets/apple_m5_max.json) instead of probing.",
    )
    parser.add_argument("--benchmark-min-time", type=float, default=0.5)
    parser.add_argument(
        "--repeats",
        type=int,
        default=4,
        help="RunGen launches per scheduler, interleaved in balanced ABBA order "
        "(use an even count; 1 reproduces a single sequential launch).",
    )
    parser.add_argument(
        "--tune-repeats",
        type=int,
        default=1,
        help="Independent PGAS tunings per PGAS-family scheduler, each with its own schedule "
        "cache. A single tuning is one sample of a search whose result can vary between runs; "
        "with several, the PGAS A/B ratio is the median over tunings and its range shows the "
        "search variance.",
    )
    parser.add_argument("--output-json", type=pathlib.Path, default=None)
    parser.add_argument("--output-md", type=pathlib.Path, default=None)
    parser.add_argument(
        "--quiet-max-busy",
        type=float,
        default=0.0,
        help="Before each timed launch, wait until whole-machine CPU busy %% is at most this "
        "(0 disables); the observed load is recorded per launch.",
    )
    parser.add_argument("--quiet-timeout", type=float, default=300.0)
    parser.add_argument(
        "--interface-facts",
        choices=("auto", "on", "off", "both"),
        default="auto",
        help="Generator interface facts (buffer strides, alignment, even sizes) for apps that "
        "declare `interface_facts`: 'auto' = manual schedule only (historical behavior), "
        "'on'/'off' = every scheduler, 'both' = build each scheduler with facts off "
        f"(<sched>) and on (<sched>{FACTS_SUFFIX}) and report the facts effect.",
    )
    parser.add_argument(
        "--verify",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="Numerically verify every Halide scheduler's output against a reference binary "
        "on identical deterministic inputs (enabled by default; pass --no-verify to skip).",
    )
    parser.add_argument("--verify-seed", type=int, default=12345)
    parser.add_argument("--verify-rtol", type=float, default=1e-3)
    parser.add_argument("--verify-atol", type=float, default=1e-3)
    parser.add_argument("--verify-int-atol", type=int, default=1)
    args = parser.parse_args()

    is_gpu_target = any(
        tok in args.target
        for tok in ("cuda", "opencl", "metal", "vulkan", "d3d12compute", "webgpu")
    )
    if args.apps == "all":
        apps = [
            a
            for a in APPS_CORPUS
            if (not a.gpu_only or is_gpu_target)
            and not (is_gpu_target and a.cpu_only_manual)
        ]
    else:
        selected_names = {s.strip() for s in args.apps.split(",") if s.strip()}
        apps = [a for a in APPS_CORPUS if a.name in selected_names]
    if not apps:
        print("No matching apps selected.", file=sys.stderr)
        return 1

    schedulers = [s.strip() for s in args.schedulers.split(",") if s.strip()]
    try:
        variants = [v for v in map(parse_plugin_variant, schedulers) if v is not None]
    except ValueError as e:
        print(str(e), file=sys.stderr)
        return 1
    if len({v.ident for v in variants}) != len(variants):
        print("Plugin variant labels must be unique.", file=sys.stderr)
        return 1
    if variants and os.environ.get("HL_PROFILE_GUIDED_WORKER"):
        print(
            "warning: HL_PROFILE_GUIDED_WORKER overrides every plugin variant's own worker",
            file=sys.stderr,
        )
    if args.tune_repeats < 1:
        print("--tune-repeats must be at least 1.", file=sys.stderr)
        return 1
    schedulers = [
        name
        for sched in schedulers
        for name in [sched]
        + (
            [f"{sched}{REPLICA_SEP}{k}" for k in range(2, args.tune_repeats + 1)]
            if is_pgas_family(sched)
            else []
        )
    ]
    work_dir = args.work_dir.resolve()
    src_dir = work_dir / "src"
    bld_dir = work_dir / "build"
    cache_dir = work_dir / "pgas_cache"

    if cache_dir.exists():
        shutil.rmtree(cache_dir)
    src_dir.mkdir(parents=True, exist_ok=True)
    cache_dir.mkdir(parents=True, exist_ok=True)
    for k in range(2, args.tune_repeats + 1):
        (cache_dir / f"r{k}").mkdir(exist_ok=True)

    rungen_local = src_dir / "RunGenMain.cpp"
    shutil.copy2(REPO_ROOT / "tools/RunGenMain.cpp", rungen_local)

    (src_dir / "CMakeLists.txt").write_text(
        generate_eval_cmakelists(
            apps,
            schedulers,
            args.budget_sec,
            args.num_candidates,
            cache_dir,
            rungen_local,
            args.config,
            args.interface_facts,
            args.hw_profile,
            is_gpu_target,
            args.verify,
        ),
        encoding="utf-8",
    )

    install_prefix = args.halide_install.resolve()
    env = os.environ.copy()
    bin_dir = install_prefix / "bin"
    lib_dir = install_prefix / "lib"
    env["PATH"] = f"{bin_dir}{os.pathsep}{lib_dir}{os.pathsep}{env.get('PATH', '')}"

    subprocess.run(
        [
            "cmake",
            "-G",
            "Ninja",
            "-S",
            str(src_dir),
            "-B",
            str(bld_dir),
            "-DCMAKE_C_COMPILER=cl.exe"
            if sys.platform == "win32"
            else "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_CXX_COMPILER=cl.exe"
            if sys.platform == "win32"
            else "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_BUILD_TYPE=Release",
            f"-DHalide_TARGET={args.target}",
            f"-DCMAKE_PREFIX_PATH={install_prefix.as_posix()}",
        ],
        check=True,
        env=env,
    )

    rows: list[AppEvalRow] = []
    exe_suffix = ".exe" if sys.platform == "win32" else ""
    build_timeout = (
        args.build_timeout
        if args.build_timeout > 0.0
        else max(120.0, args.budget_sec * 3.0)
    )
    pytorch_script = pathlib.Path(__file__).resolve().parent / "bench_pytorch.py"
    pytorch_prefix = (
        resolve_pytorch_prefix(args.pytorch_python) if "pytorch" in schedulers else []
    )
    pytorch_device = pytorch_device_for_target(args.target)

    for app in apps:
        row = AppEvalRow(app=app.name)
        failed_scheds: list[str] = []
        run_cmds: dict[str, list[str]] = {}
        halide_bins: dict[str, pathlib.Path] = {}
        print(f"=== Evaluating {app.name} ===", flush=True)

        if "pytorch" in schedulers and app.name in PYTORCH_SUPPORTED_APPS:
            run_cmds["pytorch"] = [
                *pytorch_prefix,
                str(pytorch_script),
                "--app",
                app.name,
                "--device",
                pytorch_device,
                "--benchmark-min-time",
                str(args.benchmark_min_time),
            ]

        builds = [
            (sched, suffix, facts)
            for sched in schedulers
            if sched != "pytorch"
            and not (sched == "manual" and is_gpu_target and not app.has_gpu_manual)
            for suffix, facts in facts_variants(app, args.interface_facts)
        ]
        for sched, suffix, facts in builds:
            key = f"{scheduler_key(sched)}{suffix}"
            target_name = f"{app.name}_{scheduler_ident(sched)}{suffix}_rungen"
            log_file = bld_dir / f"{target_name}_build.log"
            t0 = time.perf_counter()
            timed_out_build = False
            build_rc = 0
            with log_file.open("w", encoding="utf-8", errors="replace") as lf:
                proc = subprocess.Popen(
                    ["cmake", "--build", str(bld_dir), "--target", target_name],
                    env=env,
                    stdout=lf,
                    stderr=subprocess.STDOUT,
                )
                try:
                    build_rc = proc.wait(timeout=build_timeout)
                except subprocess.TimeoutExpired:
                    timed_out_build = True
                    proc.kill()
                    with contextlib.suppress(subprocess.TimeoutExpired):
                        proc.wait(timeout=5.0)
            if timed_out_build:
                print(f"  [{key}] BUILD TIMED OUT", file=sys.stderr, flush=True)
                failed_scheds.append(f"timeout:{key}")
                continue
            elapsed_build = time.perf_counter() - t0
            if build_rc != 0:
                log_text = (
                    log_file.read_text(encoding="utf-8", errors="replace")
                    if log_file.exists()
                    else ""
                )
                print(
                    f"  [{key}] BUILD FAILED:\n{log_text}",
                    file=sys.stderr,
                    flush=True,
                )
                failed_scheds.append(f"build_fail:{key}")
                continue

            if sched.startswith(PLUGIN_VARIANT_PREFIX) and not suffix:
                row.pgas_variant_cold_tune_s[key] = elapsed_build
            if sched == "pgas" and not suffix:
                row.pgas_cold_tune_s = elapsed_build
                gen_exe = bld_dir / f"{app.name}_gen.generator{exe_suffix}"
                # Autoscheduler plugins are CMake MODULE libraries: `.so` on macOS as well.
                plugin_ext = ".dll" if sys.platform == "win32" else ".so"
                plugin_prefix = "" if sys.platform == "win32" else "lib"
                plugin_path = (
                    lib_dir / f"{plugin_prefix}autoschedule_profileguided{plugin_ext}"
                )
                sched_h = bld_dir / f"{app.name}_pgas.schedule.h"
                exact_target = "host-no_runtime"
                if sched_h.exists():
                    m_tgt = re.search(
                        r"// for target=([^\s]+)", sched_h.read_text(encoding="utf-8")
                    )
                    if m_tgt:
                        exact_target = f"{m_tgt.group(1)}-no_runtime"
                if gen_exe.exists() and plugin_path.exists():
                    warm_cmd = [
                        str(gen_exe),
                        "-g",
                        app.generator_name,
                        "-f",
                        f"{app.name}_warm",
                        "-e",
                        "schedule",
                        "-p",
                        str(plugin_path),
                        "-o",
                        str(bld_dir),
                        f"target={exact_target}",
                        "autoscheduler=ProfileGuided",
                        f"autoscheduler.budget_sec={args.budget_sec}",
                        f"autoscheduler.num_candidates={args.num_candidates}",
                        f"autoscheduler.cache_dir={cache_dir.as_posix()}",
                    ]
                    if args.config is not None:
                        warm_cmd.append(
                            f"autoscheduler.config={args.config.resolve().as_posix()}"
                        )
                    if args.hw_profile is not None:
                        warm_cmd.append(
                            f"autoscheduler.hw_profile={args.hw_profile.resolve().as_posix()}"
                        )
                    warm_cmd.extend(variant_params(app, facts).split())
                    try:
                        tw0 = time.perf_counter()
                        wproc = subprocess.run(
                            warm_cmd,
                            env=env,
                            capture_output=True,
                            text=True,
                            timeout=15.0,
                        )
                        if wproc.returncode == 0:
                            row.pgas_warm_tune_ms = (time.perf_counter() - tw0) * 1000.0
                    except subprocess.TimeoutExpired:
                        pass

            bin_path = bld_dir / f"{target_name}{exe_suffix}"
            halide_bins[key] = bin_path
            run_cmd = [
                str(bin_path),
                "--benchmarks=all",
                f"--benchmark_min_time={args.benchmark_min_time}",
            ]
            if app.rungen_args:
                run_cmd.extend(app.rungen_args)
            else:
                run_cmd.append("--estimate_all")
            run_cmds[key] = run_cmd

        # Interleaved measurement: one process per launch, balanced order across schedulers.
        samples: dict[str, dict[int, float]] = {s: {} for s in run_cmds}
        for rnd, sched in balanced_launch_order(list(run_cmds), args.repeats):
            if sched not in run_cmds:
                continue  # dropped after an earlier failed launch
            if args.quiet_max_busy > 0:
                busy = wait_for_quiet(args.quiet_max_busy, args.quiet_timeout)
                row.launch_busy_pct.setdefault(sched, []).append(round(busy, 1))
            try:
                run_proc = subprocess.run(
                    run_cmds[sched],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=60.0,
                )
            except subprocess.TimeoutExpired:
                print(f"  [{sched}] RUN TIMED OUT", file=sys.stderr, flush=True)
                failed_scheds.append(f"run_timeout:{sched}")
                del run_cmds[sched]
                continue
            sec = parse_rungen_seconds(run_proc.stdout + "\n" + run_proc.stderr)
            if run_proc.returncode != 0 or sec is None:
                print(
                    f"  [{sched}] RUN FAILED:\n{run_proc.stdout}\n{run_proc.stderr}",
                    file=sys.stderr,
                    flush=True,
                )
                failed_scheds.append(f"run_fail:{sched}")
                del run_cmds[sched]
                continue
            samples[sched][rnd] = sec * 1000.0

        for sched in run_cmds:
            vals = [samples[sched][r] for r in sorted(samples[sched])]
            row.samples_ms[sched] = vals
            ms = statistics.median(vals)
            spread = (
                f" (range {min(vals):.4f}-{max(vals):.4f}, n={len(vals)})"
                if len(vals) > 1
                else ""
            )
            print(f"  [{sched:14s}] {ms:.4f} ms{spread}", flush=True)

            if sched == "manual":
                row.manual_ms = ms
            elif sched == "mullapudi2016":
                row.mullapudi_ms = ms
            elif sched == "li2018":
                row.li2018_ms = ms
            elif sched == "adams2019":
                row.adams2019_ms = ms
            elif sched == "anderson2021":
                row.anderson2021_ms = ms
            elif sched == "pytorch":
                row.pytorch_ms = ms
            elif sched == "pgas":
                row.pgas_ms = ms

        if args.verify and halide_bins:
            verify_bins = {k: v for k, v in halide_bins.items() if k in run_cmds}
            ref_bin: pathlib.Path | None = verify_bins.get("manual")
            if ref_bin is None and (not app.gpu_only or is_gpu_target):
                ref_target = f"{app.name}_verify_ref_rungen"
                try:
                    ref_build = subprocess.run(
                        ["cmake", "--build", str(bld_dir), "--target", ref_target],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=build_timeout,
                        check=False,
                    )
                    if ref_build.returncode == 0:
                        ref_bin = bld_dir / f"{ref_target}{exe_suffix}"
                    else:
                        print(
                            f"  [verify] reference build failed ({ref_target}):\n"
                            f"{ref_build.stdout}\n{ref_build.stderr}",
                            file=sys.stderr,
                            flush=True,
                        )
                except subprocess.TimeoutExpired:
                    print(
                        f"  [verify] reference build timed out ({ref_target})",
                        file=sys.stderr,
                        flush=True,
                    )
            if ref_bin is None and len(verify_bins) >= 2:
                non_pgas = [k for k in verify_bins if not is_pgas_family(k)]
                ref_bin = verify_bins[non_pgas[0]] if non_pgas else None

            if ref_bin is None or not verify_bins:
                row.verify_summary = "skip(no_ref)"
            else:
                v_res = verify_app_outputs(
                    app,
                    ref_bin,
                    verify_bins,
                    work_dir / "verify",
                    env,
                    seed=args.verify_seed,
                    rtol=args.verify_rtol,
                    atol=args.verify_atol,
                    int_atol=args.verify_int_atol,
                )
                bad = [k for k, info in v_res.items() if not info.get("ok")]
                # On GPU targets with `--interface-facts off`, some handwritten GPU schedules
                # (e.g. `camera_pipe`) fail without generator bounds promises; verify non-manual
                # schedulers against an unscheduled CPU `verify_ref` binary before flagging them.
                if (
                    bad
                    and is_gpu_target
                    and not app.gpu_only
                    and ref_bin == verify_bins.get("manual")
                ):
                    ref_target = f"{app.name}_verify_ref_rungen"
                    try:
                        ref_build = subprocess.run(
                            ["cmake", "--build", str(bld_dir), "--target", ref_target],
                            env=env,
                            capture_output=True,
                            text=True,
                            timeout=build_timeout,
                            check=False,
                        )
                        if ref_build.returncode == 0:
                            cpu_ref_bin = bld_dir / f"{ref_target}{exe_suffix}"
                            non_man_bins = {
                                k: v for k, v in verify_bins.items() if k != "manual"
                            }
                            v_res = verify_app_outputs(
                                app,
                                cpu_ref_bin,
                                non_man_bins,
                                work_dir / "verify",
                                env,
                                seed=args.verify_seed,
                                rtol=args.verify_rtol,
                                atol=args.verify_atol,
                                int_atol=args.verify_int_atol,
                            )
                            bad = [k for k, info in v_res.items() if not info.get("ok")]
                    except subprocess.TimeoutExpired:
                        pass
                row.verify_results = v_res
                if bad:
                    row.verify_summary = f"FAIL({','.join(bad)})"
                    for k in bad:
                        failed_scheds.append(f"verify_fail:{k}")
                        print(
                            f"  [verify FAIL   ] {k}: {v_res[k].get('detail')}",
                            file=sys.stderr,
                            flush=True,
                        )
                else:
                    checked = [
                        info
                        for k, info in v_res.items()
                        if info.get("detail") != "reference"
                    ]
                    worst_abs = max(
                        (float(info.get("max_abs", 0.0)) for info in checked),
                        default=0.0,
                    )
                    row.verify_summary = f"ok (max={worst_abs:.2e})"
                    print(
                        f"  [verify ok     ] {len(checked)}/{len(checked)} schedulers match reference "
                        f"(worst max_abs={worst_abs:.3e})",
                        flush=True,
                    )

        row.status = "ok" if not failed_scheds else ",".join(failed_scheds)
        pgas_samples = samples.get("pgas", {}) if "pgas" in run_cmds else {}

        def paired_speedup(sched: str) -> float | None:
            if sched not in run_cmds:
                return None
            ratios = paired_ratios(samples[sched], pgas_samples)
            return statistics.median(ratios) if ratios else None

        row.speedup_vs_manual = paired_speedup("manual")
        row.speedup_vs_mullapudi = paired_speedup("mullapudi2016")
        row.speedup_vs_li2018 = paired_speedup("li2018")
        row.speedup_vs_adams2019 = paired_speedup("adams2019")
        row.speedup_vs_anderson2021 = paired_speedup("anderson2021")
        row.speedup_vs_pytorch = paired_speedup("pytorch")
        if "manual" in run_cmds:
            manual_ratios = paired_ratios(samples["manual"], pgas_samples)
            if manual_ratios:
                row.speedup_vs_manual_min = min(manual_ratios)
                row.speedup_vs_manual_max = max(manual_ratios)
        for key in run_cmds:
            base = key.removesuffix(FACTS_SUFFIX)
            if base != key and base in run_cmds:
                facts_ratios = paired_ratios(samples[base], samples[key])
                if facts_ratios:
                    row.facts_effect[base] = statistics.median(facts_ratios)
        # Group tuning replicas of each PGAS-family scheduler; compare replica k of every later
        # group with replica k of the first (paired, same rounds).
        groups: dict[str, dict[int, str]] = {}
        for key in run_cmds:
            if is_pgas_family(key.removesuffix(FACTS_SUFFIX)):
                group, replica = ab_group(key)
                groups.setdefault(group, {})[replica] = key
        for group, reps in groups.items():
            row.pgas_tuned_ms[group] = statistics.median(
                statistics.median(samples[k].values()) for k in reps.values()
            )
        group_names = list(groups)
        for group in group_names[1:]:
            base_reps, var_reps = groups[group_names[0]], groups[group]
            per_replica = []
            for replica in sorted(set(base_reps) & set(var_reps)):
                ab_ratios = paired_ratios(
                    samples[base_reps[replica]], samples[var_reps[replica]]
                )
                if ab_ratios:
                    per_replica.append(ab_ratios)
            if len(per_replica) == 1:
                ratios = per_replica[0]
                row.pgas_ab[f"{group} vs {group_names[0]}"] = (
                    statistics.median(ratios),
                    min(ratios),
                    max(ratios),
                )
            elif per_replica:
                medians = [statistics.median(ratios) for ratios in per_replica]
                row.pgas_ab[f"{group} vs {group_names[0]}"] = (
                    statistics.median(medians),
                    min(medians),
                    max(medians),
                )
        manual_f, pgas_f = f"manual{FACTS_SUFFIX}", f"pgas{FACTS_SUFFIX}"
        if manual_f in run_cmds and pgas_f in run_cmds:
            facts_ratios = paired_ratios(samples[manual_f], samples[pgas_f])
            if facts_ratios:
                row.speedup_vs_manual_facts = statistics.median(facts_ratios)
        rows.append(row)

    md_report = format_markdown_report(rows, schedulers, args.tune_repeats)
    print("\n" + md_report)

    if args.output_md:
        args.output_md.write_text(md_report, encoding="utf-8")
    if args.output_json:
        args.output_json.write_text(
            json.dumps([asdict(r) for r in rows], indent=2),
            encoding="utf-8",
        )

    return 0 if all(r.status == "ok" for r in rows) else 1


if __name__ == "__main__":
    sys.exit(main())
