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
import contextlib
import hashlib
import json
import math
import os
import pathlib
import re
import shutil
import statistics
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
    # The generator has an `interface_facts=auto|on|off` GeneratorParam.
    has_interface_facts: bool = False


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
    pgas_ms: float | None = None
    pgas_cold_tune_s: float | None = None
    pgas_warm_tune_ms: float | None = None
    speedup_vs_manual: float | None = None
    speedup_vs_mullapudi: float | None = None
    speedup_vs_li2018: float | None = None
    speedup_vs_adams2019: float | None = None
    speedup_vs_anderson2021: float | None = None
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
    if has_anderson:
        out = [
            "# PGAS `apps/` GPU Evaluation Scorecard",
            "",
            "| App | Manual (ms) | Li2018 (ms) | Anderson2021 (ms) | PGAS (ms) | PGAS vs Manual | PGAS vs Li2018 | PGAS vs Anderson2021 | Cold Tune (s) | Warm Hit (ms) | Status |",
            "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |",
        ]
    else:
        out = [
            "# PGAS `apps/` Evaluation Scorecard",
            "",
            "| App | Manual (ms) | Mullapudi2016 (ms) | Li2018 (ms) | Adams2019 (ms) | PGAS (ms) | PGAS vs Manual | PGAS vs Mullapudi | PGAS vs Li2018 | PGAS vs Adams2019 | Cold Tune (s) | Warm Hit (ms) | Status |",
            "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |",
        ]

    manual_speedups: list[float] = []
    mullapudi_speedups: list[float] = []
    li2018_speedups: list[float] = []
    adams_speedups: list[float] = []
    anderson_speedups: list[float] = []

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
        if has_anderson:
            out.append(
                f"| `{r.app}` | {fmt(r.manual_ms)} | {fmt(r.li2018_ms)} | "
                f"{fmt(r.anderson2021_ms)} | {fmt(r.pgas_ms)} | "
                f"{vs_manual(r)} | "
                f"{fmt(r.speedup_vs_li2018, '.2f', 'x')} | "
                f"{fmt(r.speedup_vs_anderson2021, '.2f', 'x')} | "
                f"{fmt(r.pgas_cold_tune_s, '.2f')} | "
                f"{fmt(r.pgas_warm_tune_ms, '.1f')} | {r.status} |"
            )
        else:
            out.append(
                f"| `{r.app}` | {fmt(r.manual_ms)} | {fmt(r.mullapudi_ms)} | "
                f"{fmt(r.li2018_ms)} | {fmt(r.adams2019_ms)} | {fmt(r.pgas_ms)} | "
                f"{vs_manual(r)} | "
                f"{fmt(r.speedup_vs_mullapudi, '.2f', 'x')} | "
                f"{fmt(r.speedup_vs_li2018, '.2f', 'x')} | "
                f"{fmt(r.speedup_vs_adams2019, '.2f', 'x')} | "
                f"{fmt(r.pgas_cold_tune_s, '.2f')} | "
                f"{fmt(r.pgas_warm_tune_ms, '.1f')} | {r.status} |"
            )

    gm_manual = geomean(manual_speedups)
    gm_mullapudi = geomean(mullapudi_speedups)
    gm_li2018 = geomean(li2018_speedups)
    gm_adams = geomean(adams_speedups)
    gm_anderson = geomean(anderson_speedups)
    min_manual = min(manual_speedups) if manual_speedups else None
    wins_manual = sum(1 for s in manual_speedups if s >= 1.0)
    wins_mullapudi = sum(1 for s in mullapudi_speedups if s >= 1.0)
    wins_li2018 = sum(1 for s in li2018_speedups if s >= 1.0)
    wins_adams = sum(1 for s in adams_speedups if s >= 1.0)
    wins_anderson = sum(1 for s in anderson_speedups if s >= 1.0)

    n_total = len(rows)
    ok_manual = sum(1 for r in rows if r.manual_ms is not None)
    ok_mullapudi = sum(1 for r in rows if r.mullapudi_ms is not None)
    ok_li2018 = sum(1 for r in rows if r.li2018_ms is not None)
    ok_adams = sum(1 for r in rows if r.adams2019_ms is not None)
    ok_anderson = sum(1 for r in rows if r.anderson2021_ms is not None)
    ok_pgas = sum(1 for r in rows if r.pgas_ms is not None)

    out.extend(
        [
            "",
            "## Summary Metrics",
            "",
            f"- **Evaluated Pipelines**: {n_total}",
        ]
    )
    if has_anderson:
        out.extend(
            [
                f"- **Pipeline Completion Reliability**: PGAS {ok_pgas}/{n_total} | Manual {ok_manual}/{n_total} | Li2018 {ok_li2018}/{n_total} | Anderson2021 {ok_anderson}/{n_total}",
                f"- **GeoMean Speedup vs. Handwritten (`apps/`)**: {fmt(gm_manual, '.3f', 'x')} (Win/Tie: {wins_manual}/{len(manual_speedups)}, Worst-Case Tail: {fmt(min_manual, '.3f', 'x')})",
                f"- **GeoMean Speedup vs. `Li2018`**: {fmt(gm_li2018, '.3f', 'x')} (Win/Tie: {wins_li2018}/{len(li2018_speedups)})",
                f"- **GeoMean Speedup vs. `Anderson2021`**: {fmt(gm_anderson, '.3f', 'x')} (Win/Tie: {wins_anderson}/{len(anderson_speedups)})",
                "",
            ]
        )
    else:
        out.extend(
            [
                f"- **Pipeline Completion Reliability**: PGAS {ok_pgas}/{n_total} | Manual {ok_manual}/{n_total} | Mullapudi2016 {ok_mullapudi}/{n_total} | Li2018 {ok_li2018}/{n_total} | Adams2019 {ok_adams}/{n_total}",
                f"- **GeoMean Speedup vs. Handwritten (`apps/`)**: {fmt(gm_manual, '.3f', 'x')} (Win/Tie: {wins_manual}/{len(manual_speedups)}, Worst-Case Tail: {fmt(min_manual, '.3f', 'x')})",
                f"- **GeoMean Speedup vs. `Mullapudi2016`**: {fmt(gm_mullapudi, '.3f', 'x')} (Win/Tie: {wins_mullapudi}/{len(mullapudi_speedups)})",
                f"- **GeoMean Speedup vs. `Li2018`**: {fmt(gm_li2018, '.3f', 'x')} (Win/Tie: {wins_li2018}/{len(li2018_speedups)})",
                f"- **GeoMean Speedup vs. `Adams2019`**: {fmt(gm_adams, '.3f', 'x')} (Win/Tie: {wins_adams}/{len(adams_speedups)})",
                "",
            ]
        )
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

    for app in apps:
        row = AppEvalRow(app=app.name)
        failed_scheds: list[str] = []
        run_cmds: dict[str, list[str]] = {}
        print(f"=== Evaluating {app.name} ===", flush=True)

        builds = [
            (sched, suffix, facts)
            for sched in schedulers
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
                    build_rc = proc.wait(timeout=max(120.0, args.budget_sec * 3.0))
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
                            timeout=5.0,
                        )
                        if wproc.returncode == 0:
                            row.pgas_warm_tune_ms = (time.perf_counter() - tw0) * 1000.0
                    except subprocess.TimeoutExpired:
                        pass

            run_cmd = [
                str(bld_dir / f"{target_name}{exe_suffix}"),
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
            elif sched == "pgas":
                row.pgas_ms = ms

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
