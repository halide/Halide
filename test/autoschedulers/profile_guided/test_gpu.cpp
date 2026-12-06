#include "Halide.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace Halide;

namespace {

Pipeline build_gpu_motif_pipeline(Buffer<float, 3> &in) {
    Var x("x"), y("y"), c("c"), dx("dx"), dy("dy");
    Func clamped = BoundaryConditions::repeat_edge(in);

    // 4D patch-difference + 2D stencil + RDom accumulation motif (exercises 4.1, 4.3, 4.4).
    Func patch_diff("patch_diff");
    patch_diff(x, y, dx, dy) =
        (clamped(x, y, 0) - clamped(x + dx, y + dy, 0)) *
        (clamped(x, y, 0) - clamped(x + dx, y + dy, 0));

    Func patch_blur("patch_blur");
    patch_blur(x, y, dx, dy) =
        0.5f * patch_diff(x, y, dx, dy) +
        0.25f * (patch_diff(x - 1, y, dx, dy) + patch_diff(x + 1, y, dx, dy));

    RDom r(-1, 3, -1, 3, "r_patch");
    Func accum("accum");
    accum(x, y, c) = 0.0f;
    accum(x, y, c) += (1.0f / (1.0f + patch_blur(x, y, r.x, r.y))) * clamped(x + r.x, y + r.y, c);

    Func out("out_gpu");
    out(x, y, c) = accum(x, y, c) * (1.0f / 9.0f);
    out.set_estimates({{0, 64}, {0, 64}, {0, 3}});
    return Pipeline(out);
}

bool verify_multibackend_gpu_codegen(Buffer<float, 3> &in) {
    const Target host_base = get_host_target()
                                 .without_feature(Target::CUDA)
                                 .without_feature(Target::Metal)
                                 .without_feature(Target::Vulkan)
                                 .without_feature(Target::D3D12Compute)
                                 .without_feature(Target::OpenCL)
                                 .without_feature(Target::WebGPU);

    struct BackendSpec {
        const char *name;
        Target target;
    };

    const std::vector<BackendSpec> backends = {
        {"OpenCL", host_base.with_feature(Target::OpenCL)},
        {"Metal", host_base.with_feature(Target::Metal)},
        {"Vulkan", host_base.with_feature(Target::Vulkan)},
        {"D3D12Compute", host_base.with_feature(Target::D3D12Compute)},
        {"WebGPU", host_base.with_feature(Target::WebGPU)},
        {"CUDA", host_base.with_feature(Target::CUDA).with_feature(Target::CUDACapability80)},
    };

    std::filesystem::path tmp_json =
        std::filesystem::temp_directory_path() / "halide_pgas_gpu_sched.json";

    for (const BackendSpec &bs : backends) {
        if (!bs.target.supported()) {
            std::cout << "Skipping unsupported LLVM target backend: " << bs.name << "\n";
            continue;
        }
        std::cout << "Testing GPU backend: " << bs.name << std::endl;

        std::filesystem::remove(tmp_json);
        Pipeline p = build_gpu_motif_pipeline(in);
        AutoschedulerParams params(
            "ProfileGuided",
            {
                {"budget_sec", "8"},
                {"num_candidates", "6"},
                {"strict_determinism", "1"},
                {"schedule_out", tmp_json.string()},
            });

        AutoSchedulerResults res = p.apply_autoscheduler(bs.target, params);
        if (res.schedule_source.empty()) {
            std::cerr << "Empty schedule_source for GPU backend " << bs.name << "\n";
            return false;
        }
        if (!std::filesystem::exists(tmp_json)) {
            std::cerr << "Missing schedule_out JSON for GPU backend " << bs.name << "\n";
            return false;
        }

        // Compile device module (invoking CodeGen_*_Dev shader/kernel emitter) to verify legality.
        const Target no_rt = bs.target.with_feature(Target::NoRuntime);
        Module mod = p.compile_to_module(p.infer_arguments(), "pgas_gpu_" + std::string(bs.name), no_rt);
        if (mod.functions().empty()) {
            std::cerr << "Empty compiled Module for GPU backend " << bs.name << "\n";
            return false;
        }

        // Replay exported ScheduleTree JSON onto a fresh Pipeline in <1 ms.
        Pipeline p_replay = build_gpu_motif_pipeline(in);
        AutoschedulerParams replay_params(
            "ProfileGuided",
            {
                {"schedule_in", tmp_json.string()},
            });
        AutoSchedulerResults replay_res = p_replay.apply_autoscheduler(bs.target, replay_params);
        if (replay_res.schedule_source.empty()) {
            std::cerr << "Empty schedule_source on JSON replay for " << bs.name << "\n";
            return false;
        }
    }

    std::filesystem::remove(tmp_json);
    return true;
}

bool verify_live_gpu_execution_if_available(Buffer<float, 3> &in) {
    const Target jit_target = get_jit_target_from_environment();
    if (!jit_target.has_gpu_feature()) {
        return true;
    }

    Pipeline ref_p = build_gpu_motif_pipeline(in);
    Buffer<float, 3> ref_out(64, 64, 3);
    ref_p.realize(ref_out, get_host_target());

    Pipeline gpu_p = build_gpu_motif_pipeline(in);
    AutoschedulerParams params(
        "ProfileGuided",
        {
            {"budget_sec", "15"},
            {"num_candidates", "6"},
            {"profile_runs", "2"},
            {"warmup_runs", "1"},
            {"sandbox_mode", "in_process"},
        });
    gpu_p.apply_autoscheduler(jit_target, params);

    Buffer<float, 3> gpu_out(64, 64, 3);
    gpu_p.realize(gpu_out, jit_target);
    gpu_out.copy_to_host();

    for (int cc = 0; cc < 3; ++cc) {
        for (int yy = 0; yy < 64; ++yy) {
            for (int xx = 0; xx < 64; ++xx) {
                if (std::abs(gpu_out(xx, yy, cc) - ref_out(xx, yy, cc)) > 1e-4f) {
                    std::cerr << "Live GPU output mismatch at (" << xx << "," << yy << "," << cc << ")\n";
                    return false;
                }
            }
        }
    }
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <path-to-autoschedule_profileguided>\n";
        return 1;
    }

    try {
        load_plugin(argv[1]);

        Buffer<float, 3> in(64, 64, 3);
        for (int cc = 0; cc < 3; ++cc) {
            for (int yy = 0; yy < 64; ++yy) {
                for (int xx = 0; xx < 64; ++xx) {
                    in(xx, yy, cc) = static_cast<float>((xx * 11 + yy * 17 + cc * 23) % 197) / 197.0f;
                }
            }
        }

        if (!verify_multibackend_gpu_codegen(in)) {
            return 1;
        }
        if (!verify_live_gpu_execution_if_available(in)) {
            return 1;
        }
    } catch (const Halide::Error &e) {
        std::cerr << "Halide::Error: " << e.what() << std::endl;
        return 1;
    } catch (const std::exception &e) {
        std::cerr << "std::exception: " << e.what() << std::endl;
        return 1;
    }

    std::cout << "Success!\n";
    return 0;
}
