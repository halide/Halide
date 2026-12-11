// Property-based randomized DAG fuzzer & metamorphic equivalence verifier for
// the ProfileGuided (PGAS) Algebraic Spanning Grammar.
//
// Synthesizes diverse random Halide DAGs (1D-5D domains, non-power-of-two prime
// bounds, stencils, rational upsamples/downsamples, transposes, associative and
// sequential RDom reductions, boundary conditions, and Tuple outputs) and verifies
// two strict invariants across generated ScheduleTree candidates:
//   1. Zero Halide lowering / JIT compilation errors (`compile_jit` succeeds).
//   2. Bitwise / floating-point associativity equivalence against an unscheduled
//      `compute_root()` reference pipeline.

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Profile.h"
#include "pruner/Pruner.h"
#include "runner/Bindings.h"
#include "schedule/Schedule.h"
#include "synthesis/Candidates.h"
#include "synthesis/Placement.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>
#include <string>
#include <vector>

using namespace Halide;
using namespace Halide::Internal::Autoscheduler::ProfileGuided;

namespace {

void materialize_all_root_reference(Pipeline &ref_pipe) {
    std::vector<Halide::Internal::Function> outs;
    for (const Func &f : ref_pipe.outputs()) {
        outs.push_back(f.function());
    }
    std::map<std::string, Halide::Internal::Function> env;
    for (const auto &fn : outs) {
        auto sub = Halide::Internal::find_transitive_calls(fn);
        env.insert(sub.begin(), sub.end());
    }
    for (auto &[_, fn] : env) {
        if (!fn.has_extern_definition()) {
            Func(fn).compute_root();
        }
    }
}

struct FuzzCase {
    std::string name;
    Pipeline pipeline;
    std::vector<int> output_extents;
    bool is_tuple = false;
    float abs_tol = 1e-4f;
};

FuzzCase build_random_dag(int case_idx, std::mt19937_64 &rng) {
    Var x("x"), y("y"), c("c"), z("z"), w("w");
    std::uniform_int_distribution<int> prime_w_dist(0, 3);
    constexpr int kWidths[4] = {53, 67, 83, 97};
    constexpr int kHeights[4] = {41, 59, 71, 89};
    const int W = kWidths[prime_w_dist(rng)];
    const int H = kHeights[prime_w_dist(rng)];

    const int pattern = case_idx % 6;
    FuzzCase fc;
    fc.name = "fuzz_dag_" + std::to_string(case_idx) + "_pat" + std::to_string(pattern);

    if (pattern == 0) {
        // 1D non-power-of-two stencil + associative RDom reduction.
        Buffer<float> in(W + 16);
        for (int i = 0; i < in.width(); ++i) {
            in(i) = std::sin(0.13f * static_cast<float>(i));
        }
        Func clamped = BoundaryConditions::repeat_edge(in);
        Func s1("s1_" + std::to_string(case_idx));
        s1(x) = 0.5f * clamped(x) + 0.25f * (clamped(x - 1) + clamped(x + 1));

        Func red("red_" + std::to_string(case_idx));
        RDom r(0, 5);
        red(x) = 0.0f;
        red(x) += s1(x + r) * (0.2f * cast<float>(r + 1));
        red.set_estimates({{0, W}});

        fc.pipeline = Pipeline(red);
        fc.output_extents = {W};
        return fc;
    }

    if (pattern == 1) {
        // 2D transpose + sequential column recurrence + 3x3 stencil.
        const int N = 47;
        Buffer<float> in(N, N);
        for (int j = 0; j < N; ++j) {
            for (int i = 0; i < N; ++i) {
                in(i, j) = 0.01f * static_cast<float>((i * 7 + j * 13) % 29);
            }
        }
        Func scan("scan_" + std::to_string(case_idx));
        scan(x, y) = in(x, y);
        RDom ry(1, N - 1);
        scan(x, ry) = 0.75f * scan(x, ry - 1) + 0.25f * in(x, ry);

        Func tr("tr_" + std::to_string(case_idx));
        tr(x, y) = scan(y, x);

        Func out("out_" + std::to_string(case_idx));
        out(x, y) = 0.5f * tr(x, y) + 0.5f * tr(clamp(x + 1, 0, N - 1), clamp(y - 1, 0, N - 1));
        out.set_estimates({{0, N}, {0, N}});

        fc.pipeline = Pipeline(out);
        fc.output_extents = {N, N};
        return fc;
    }

    if (pattern == 2) {
        // 3D multi-stage pyramid downsample (2x) + rational upsample (x/2, y/2) + cross-channel mix.
        Buffer<float> in(W, H, 3);
        for (int ch = 0; ch < 3; ++ch) {
            for (int j = 0; j < H; ++j) {
                for (int i = 0; i < W; ++i) {
                    in(i, j, ch) = std::cos(0.05f * static_cast<float>(i + j * 3 + ch * 11));
                }
            }
        }
        Func clamped = BoundaryConditions::repeat_edge(in);
        Func luma("luma_" + std::to_string(case_idx));
        luma(x, y) = 0.25f * clamped(x, y, 0) + 0.5f * clamped(x, y, 1) + 0.25f * clamped(x, y, 2);

        Func down("down_" + std::to_string(case_idx));
        down(x, y) = 0.25f * (luma(2 * x, 2 * y) + luma(2 * x + 1, 2 * y) +
                              luma(2 * x, 2 * y + 1) + luma(2 * x + 1, 2 * y + 1));

        Func out("out_" + std::to_string(case_idx));
        out(x, y, c) = clamped(x, y, c) + 0.5f * down(x / 2, y / 2);
        out.set_estimates({{0, W}, {0, H}, {0, 3}});

        fc.pipeline = Pipeline(out);
        fc.output_extents = {W, H, 3};
        return fc;
    }

    if (pattern == 3) {
        // 4D tensor contraction + pointwise activation.
        const int X = 29, Y = 19, C = 4, B = 2;
        Buffer<float> act(X + 2, Y + 2, 6, B);
        for (int b = 0; b < B; ++b) {
            for (int k = 0; k < 6; ++k) {
                for (int j = 0; j < Y + 2; ++j) {
                    for (int i = 0; i < X + 2; ++i) {
                        act(i, j, k, b) = 0.02f * static_cast<float>((i + j * 3 + k * 5 + b * 7) % 17);
                    }
                }
            }
        }
        Func pre("pre_" + std::to_string(case_idx));
        pre(x, y, c, z) = act(x, y, c, z) + 0.1f;

        Func conv("conv_" + std::to_string(case_idx));
        RDom r(0, 3, 0, 3, 0, 6);
        conv(x, y, c, z) = 0.0f;
        conv(x, y, c, z) += pre(x + r.x, y + r.y, r.z, z) * (0.05f * cast<float>((c + r.z) % 5 + 1));

        Func out("out_" + std::to_string(case_idx));
        out(x, y, c, z) = max(0.0f, conv(x, y, c, z));
        out.set_estimates({{0, X}, {0, Y}, {0, C}, {0, B}});

        fc.pipeline = Pipeline(out);
        fc.output_extents = {X, Y, C, B};
        fc.abs_tol = 5e-4f;
        return fc;
    }

    if (pattern == 4) {
        // 5D multi-update algebraic tensor stage (Cholesky/solve style) consumed by 3D output.
        const int X = 23, Y = 17, Z = 3;
        Buffer<float> grid(X, Y, Z, 3);
        for (int c_i = 0; c_i < 3; ++c_i) {
            for (int z_i = 0; z_i < Z; ++z_i) {
                for (int y_i = 0; y_i < Y; ++y_i) {
                    for (int x_i = 0; x_i < X; ++x_i) {
                        grid(x_i, y_i, z_i, c_i) = 1.0f + 0.1f * static_cast<float>((x_i + y_i + z_i + c_i) % 9);
                    }
                }
            }
        }
        Func mat("mat_" + std::to_string(case_idx));
        mat(x, y, z, c, w) = undef<float>();
        mat(x, y, z, 0, 0) = grid(x, y, z, 0) + 2.0f;
        mat(x, y, z, 0, 1) = 0.25f * grid(x, y, z, 1);
        mat(x, y, z, 1, 0) = 0.25f * grid(x, y, z, 1);
        mat(x, y, z, 1, 1) = grid(x, y, z, 2) + 2.0f;
        mat(x, y, z, 1, 1) -= mat(x, y, z, 1, 0) * (mat(x, y, z, 0, 1) / mat(x, y, z, 0, 0));

        Func out("out_" + std::to_string(case_idx));
        out(x, y, z) = mat(x, y, z, 0, 0) + mat(x, y, z, 1, 1);
        out.set_estimates({{0, X}, {0, Y}, {0, Z}});

        fc.pipeline = Pipeline(out);
        fc.output_extents = {X, Y, Z};
        return fc;
    }

    // Pattern 5: Multi-output Tuple + sibling shared producer (`compute_with` & Tuple coverage).
    Buffer<float> in(W + 4, H + 4);
    for (int j = 0; j < H + 4; ++j) {
        for (int i = 0; i < W + 4; ++i) {
            in(i, j) = std::sin(0.07f * static_cast<float>(i)) * std::cos(0.09f * static_cast<float>(j));
        }
    }
    Func shared("shared_" + std::to_string(case_idx));
    shared(x, y) = 0.5f * in(x + 1, y + 1) + 0.25f * (in(x, y + 1) + in(x + 2, y + 1));

    Func gx("gx_" + std::to_string(case_idx)), gy("gy_" + std::to_string(case_idx));
    gx(x, y) = shared(x + 1, y) - shared(x, y);
    gy(x, y) = shared(x, y + 1) - shared(x, y);

    Func tup("tup_" + std::to_string(case_idx));
    tup(x, y) = Tuple(gx(x, y) * gx(x, y) + gy(x, y) * gy(x, y), gx(x, y) + gy(x, y));
    tup.set_estimates({{0, W}, {0, H}});

    fc.pipeline = Pipeline(tup);
    fc.output_extents = {W, H};
    fc.is_tuple = true;
    return fc;
}

bool compare_buffers(const Buffer<float> &ref, const Buffer<float> &got, float abs_tol, const std::string &ctx) {
    if (ref.dimensions() != got.dimensions()) {
        std::cerr << "[FAIL] " << ctx << ": dimension mismatch\n";
        return false;
    }
    bool ok = true;
    ref.for_each_element([&](const int *pos) {
        if (!ok) {
            return;
        }
        float rv = ref(pos);
        float gv = got(pos);
        float diff = std::abs(rv - gv);
        float tol = abs_tol + 1e-4f * std::abs(rv);
        if (!(diff <= tol)) {
            std::cerr << "[FAIL] " << ctx << ": mismatch ref=" << rv << " got=" << gv
                      << " diff=" << diff << "\n";
            ok = false;
        }
    });
    return ok;
}

}  // namespace

int main() {
    Target target = get_jit_target_from_environment();
    HardwareProfile hw = HardwareProfile::probe_for_target(target);
    Options opts;
    opts.num_candidates = 8;

    std::mt19937_64 rng(0x5047415346555A5AULL);
    constexpr int kNumDAGs = 12;
    int total_schedules_verified = 0;

    for (int d = 0; d < kNumDAGs; ++d) {
        try {
            FuzzCase fc = build_random_dag(d, rng);
            std::cout << "Testing " << fc.name << "...\n"
                      << std::flush;
            FuncGraphInfo dag = analyze_func_graph(fc.pipeline, target, hw, opts.tuning);
            TraceReport trace = run_proxy_trace(fc.pipeline, opts, dag);

            // Compute reference output via unscheduled `compute_root()`.
            Pipeline ref_pipe = clone_unscheduled_pipeline(fc.pipeline);
            materialize_all_root_reference(ref_pipe);

            std::vector<Buffer<>> ref_bufs;
            ref_bufs.emplace_back(Buffer<float>(fc.output_extents));
            if (fc.is_tuple) {
                ref_bufs.emplace_back(Buffer<float>(fc.output_extents));
            }
            Realization ref_rz(ref_bufs);
            ref_pipe.realize(ref_rz, target);

            // Enumerate spanning grammar candidates for every subgraph, graft combinations, and verify
            // both JIT lowering cleanliness and numerical equivalence.
            const int num_sg = std::max(1, static_cast<int>(dag.subgraphs.size()));
            std::vector<std::vector<ScheduleTree>> sg_pools(static_cast<size_t>(num_sg));
            size_t max_pool = 0;
            for (int s = 0; s < num_sg; ++s) {
                auto raw = enumerate_subgraph_candidates(
                    dag, trace, s, target, hw, 12, opts.seed + static_cast<uint64_t>(d * 31 + s), opts.tuning);
                auto ranked = filter_and_rank_candidates(
                    std::move(raw), dag, trace, s, target, hw, 6, 0, opts.tuning);
                if (ranked.empty()) {
                    std::cerr << "[FAIL] " << fc.name << ": empty ranked pool on subgraph " << s << "\n";
                    return 1;
                }
                max_pool = std::max(max_pool, ranked.size());
                sg_pools[static_cast<size_t>(s)] = std::move(ranked);
            }

            const size_t check_count = std::min<size_t>(max_pool, 5);
            for (size_t k = 0; k < check_count; ++k) {
                std::vector<ScheduleTree> per_sg(static_cast<size_t>(num_sg));
                for (int s = 0; s < num_sg; ++s) {
                    const auto &pool = sg_pools[static_cast<size_t>(s)];
                    per_sg[static_cast<size_t>(s)] = pool[k % pool.size()];
                }
                ScheduleTree cand = dag.subgraphs.empty() ? per_sg[0] : graft_subgraph_schedules(dag, per_sg);

                Pipeline cand_pipe = clone_unscheduled_pipeline(fc.pipeline);
                cand.apply_to_pipeline(cand_pipe, target);

                std::vector<Buffer<>> cand_bufs;
                cand_bufs.emplace_back(Buffer<float>(fc.output_extents));
                if (fc.is_tuple) {
                    cand_bufs.emplace_back(Buffer<float>(fc.output_extents));
                }
                Realization cand_rz(cand_bufs);
                cand_pipe.realize(cand_rz, target);

                const std::string ctx = fc.name + " [cand " + std::to_string(k) + "]";
                if (!compare_buffers(Buffer<float>(ref_rz[0]), Buffer<float>(cand_rz[0]), fc.abs_tol, ctx)) {
                    return 1;
                }
                if (fc.is_tuple &&
                    !compare_buffers(Buffer<float>(ref_rz[1]), Buffer<float>(cand_rz[1]), fc.abs_tol, ctx + " tuple[1]")) {
                    return 1;
                }
                ++total_schedules_verified;
            }
        } catch (const Halide::Error &err) {
            std::cerr << "[HALIDE ERROR] d=" << d << ": " << err.what() << "\n"
                      << std::flush;
            return 1;
        } catch (const std::exception &ex) {
            std::cerr << "[STD EXCEPTION] d=" << d << ": " << ex.what() << "\n"
                      << std::flush;
            return 1;
        }
    }

    std::cout << "Verified " << total_schedules_verified << " algebraic spanning schedules across "
              << kNumDAGs << " randomized 1D-5D DAGs.\n";
    std::cout << "Success!\n";
    return 0;
}
