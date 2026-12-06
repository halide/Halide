import json
import os
import sys
import tempfile

import halide as hl


def build_pipeline(in_buf):
    x, y, c = hl.Var("x"), hl.Var("y"), hl.Var("c")
    clamped = hl.BoundaryConditions.repeat_edge(in_buf)

    blur_x = hl.Func("py_blur_x")
    blur_x[x, y, c] = hl.f32(0.25) * (
        clamped[x - 1, y, c] + hl.f32(2.0) * clamped[x, y, c] + clamped[x + 1, y, c]
    )

    out = hl.Func("py_out")
    out[x, y, c] = hl.f32(0.25) * (
        blur_x[x, y - 1, c] + hl.f32(2.0) * blur_x[x, y, c] + blur_x[x, y + 1, c]
    )
    out.set_estimates([(0, 128), (0, 128), (0, 3)])
    return hl.Pipeline(out), out, x, y


def assert_close_buffers(got, ref, tol=1e-4):
    for cc in range(3):
        for yy in range(0, 128, 7):
            for xx in range(0, 128, 7):
                diff = abs(float(got[xx, yy, cc]) - float(ref[xx, yy, cc]))
                if diff > tol:
                    raise AssertionError(
                        f"Mismatch at ({xx}, {yy}, {cc}): got={got[xx, yy, cc]}, ref={ref[xx, yy, cc]}"
                    )


def main():
    in_buf = hl.Buffer(hl.Float(32), [128, 128, 3])
    for cc in range(3):
        for yy in range(128):
            for xx in range(128):
                in_buf[xx, yy, cc] = float((xx * 5 + yy * 9 + cc * 13) % 127) / 127.0

    target = hl.get_jit_target_from_environment()

    ref_pipe, _, _, _ = build_pipeline(in_buf)
    ref_out = ref_pipe.realize([128, 128, 3], target)

    with tempfile.TemporaryDirectory() as tmpdir:
        sched_json_path = os.path.join(tmpdir, "pgas_sched.json")

        # 1. Full mode + JSON schedule export.
        full_pipe, _, _, _ = build_pipeline(in_buf)
        full_params = hl.AutoschedulerParams(
            "ProfileGuided",
            {
                "mode": "full",
                "budget_sec": "10",
                "num_candidates": "5",
                "profile_runs": "2",
                "warmup_runs": "1",
                "sandbox_mode": "in_process",
                "schedule_out": sched_json_path,
            },
        )
        full_res = full_pipe.apply_autoscheduler(target, full_params)
        assert full_res.schedule_source, "Expected non-empty C++ schedule_source"
        with open(sched_json_path, encoding="utf-8") as f:
            sched_doc = json.load(f)
        assert sched_doc["format"] == "halide_pgas_schedule_tree"

        full_out = full_pipe.realize([128, 128, 3], target)
        full_out.copy_to_host()
        assert_close_buffers(full_out, ref_out)

        # 2. Zero-compile JSON schedule replay onto a fresh Python Pipeline.
        replay_pipe, _, _, _ = build_pipeline(in_buf)
        replay_params = hl.AutoschedulerParams(
            "ProfileGuided",
            {"schedule_in": sched_json_path},
        )
        replay_pipe.apply_autoscheduler(target, replay_params)
        replay_out = replay_pipe.realize([128, 128, 3], target)
        replay_out.copy_to_host()
        assert_close_buffers(replay_out, ref_out)

        # 3. Partial anchor mode + recursive refine mode.
        part_pipe, part_out_func, x, y = build_pipeline(in_buf)
        yo, yi = hl.Var("yo"), hl.Var("yi")
        if not target.has_gpu_feature():
            part_out_func.compute_root().split(y, yo, yi, 16).parallel(yo).vectorize(
                x, 4
            )
            part_pipe.apply_autoscheduler(
                target,
                hl.AutoschedulerParams(
                    "ProfileGuided",
                    {
                        "mode": "partial",
                        "budget_sec": "8",
                        "num_candidates": "4",
                        "profile_runs": "2",
                        "warmup_runs": "1",
                        "sandbox_mode": "in_process",
                    },
                ),
            )
            part_pipe.apply_autoscheduler(
                target,
                hl.AutoschedulerParams(
                    "ProfileGuided",
                    {
                        "mode": "refine",
                        "budget_sec": "8",
                        "num_candidates": "4",
                        "profile_runs": "2",
                        "warmup_runs": "1",
                        "sandbox_mode": "in_process",
                    },
                ),
            )
            part_buf = part_pipe.realize([128, 128, 3], target)
            part_buf.copy_to_host()
            assert_close_buffers(part_buf, ref_out)

    print("Success!")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("Usage: test.py <path-to-autoschedule_profileguided>", sys.argv)
        sys.exit(1)

    hl.load_plugin(sys.argv[1])
    main()
