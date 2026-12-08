#!/usr/bin/env python3
"""Per-app roofline floors and success targets for the PGAS `apps/` evaluation.

For each app with a generator in --build-dir, runs ProfileGuided's `experiment=work` (no
search) to get compulsory I/O bytes (every input buffer read and output written once at its
estimated size) and op counts, then combines them with measured machine ceilings
(roofline_probe) and a sweep's timings (eval_apps.py --output-json):

  floor_ms  = io_bytes / bandwidth                 (LLC bandwidth when the I/O fits in LLC)
  target_ms = max(manual_ms / 2, floor_ms / 0.85)  (2x manual, or 85% of the roofline)

Op counts are reported but not used: they include index arithmetic, boundary clamps and every
branch of a select, so they are not a lower bound on work. When the manual schedule is more than
2x faster than the floor, the algorithm reads less than its declared inputs, so the floor is
flagged as not binding and the target is 2x manual.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import statistics
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import eval_apps


def run_work_experiment(gen_exe, app, target, plugin, out_json, env):
    cmd = [
        str(gen_exe),
        "-g",
        app.generator_name,
        "-f",
        f"{app.name}_work",
        "-e",
        "schedule",
        "-o",
        str(out_json.parent),
        "-p",
        str(plugin),
        f"target={target}",
        "autoscheduler=ProfileGuided",
        "autoscheduler.experiment=work",
        f"autoscheduler.experiment_out={out_json.as_posix()}",
        *app.extra_params,
    ]
    subprocess.run(cmd, env=env, check=True, capture_output=True, text=True)
    return json.loads(out_json.read_text(encoding="utf-8"))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--halide-install", type=pathlib.Path, required=True)
    ap.add_argument(
        "--build-dir",
        type=pathlib.Path,
        required=True,
        help="eval_apps.py <work-dir>/build",
    )
    ap.add_argument("--sweep-json", type=pathlib.Path, required=True)
    ap.add_argument(
        "--machine-json", type=pathlib.Path, required=True, help="roofline_probe output"
    )
    ap.add_argument("--target", default="host")
    ap.add_argument(
        "--llc-bytes", type=float, default=64 * 2**20, help="total last-level cache"
    )
    ap.add_argument("--out-dir", type=pathlib.Path, required=True)
    ap.add_argument("--output-md", type=pathlib.Path, default=None)
    args = ap.parse_args()

    machine = json.loads(args.machine_json.read_text(encoding="utf-8"))
    sweep = {
        r["app"]: r for r in json.loads(args.sweep_json.read_text(encoding="utf-8"))
    }
    plugin = (
        args.halide_install
        / "lib"
        / (
            "autoschedule_profileguided.dll"
            if sys.platform == "win32"
            else "libautoschedule_profileguided.so"
        )
    )
    env = os.environ.copy()
    env["PATH"] = os.pathsep.join(
        [
            str(args.halide_install / "bin"),
            str(args.halide_install / "lib"),
            env.get("PATH", ""),
        ]
    )
    args.out_dir.mkdir(parents=True, exist_ok=True)
    exe = ".exe" if sys.platform == "win32" else ""

    lines = [
        "| App | I/O (MB) | GOps (not a bound) | Floor (ms) | Manual (ms) | Manual % roofline | "
        "Target (ms) | PGAS (ms) | PGAS / target |",
        "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for app in eval_apps.APPS_CORPUS:
        gen = args.build_dir / f"{app.name}_gen.generator{exe}"
        row = sweep.get(app.name)
        if not gen.exists() or row is None or row.get("manual_ms") is None:
            continue
        work = run_work_experiment(
            gen, app, args.target, plugin, args.out_dir / f"{app.name}.work.json", env
        )
        io_bytes = work["input_bytes"] + work["output_bytes"]
        bw = machine["llc_gbps"] if io_bytes <= args.llc_bytes else machine["dram_gbps"]
        bw_ms = io_bytes / (bw * 1e9) * 1e3
        ops = (
            work["float_ops"]
            + work["int_ops"]
            + work["narrow_ops"] / 2
            + 8 * work["transcendental_ops"]
        )
        floor_ms = bw_ms
        # Compare against the stronger handwritten build (with or without interface facts).
        samples = row.get("samples_ms", {})
        manual_ms = min(
            statistics.median(samples[k])
            for k in ("manual", "manual_facts")
            if samples.get(k)
        )
        pgas_runs = [
            statistics.median(samples[k])
            for k in ("pgas", "pgas_facts")
            if samples.get(k)
        ]
        pgas_ms = min(pgas_runs) if pgas_runs else None
        # A manual schedule more than 2x under the floor means the I/O estimate is wrong for this
        # app; within that, data simply stayed in cache and the roofline still applies.
        binding = manual_ms >= 0.5 * floor_ms
        target_ms = max(manual_ms / 2, floor_ms / 0.85) if binding else manual_ms / 2
        roofline_pct = (
            f"{100 * floor_ms / manual_ms:.0f}%" if binding else "not binding"
        )
        pgas_cells = (
            f"{pgas_ms:.3f} | {pgas_ms / target_ms:.2f} |" if pgas_ms else "N/A | N/A |"
        )
        lines.append(
            f"| `{app.name}` | {io_bytes / 2**20:.1f} | {ops / 1e9:.2f} | {floor_ms:.3f} | "
            f"{manual_ms:.3f} | {roofline_pct} | {target_ms:.3f} | {pgas_cells}"
        )
    report = "\n".join(lines) + "\n"
    print(report)
    if args.output_md:
        args.output_md.write_text(report, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
