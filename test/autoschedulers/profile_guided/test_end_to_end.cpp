#include "Halide.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#ifndef _WIN32
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace Halide;

namespace {

#ifndef _WIN32
// Drives `halide_profile_guided_worker --serve` directly: after a failed LOAD, a LOAD that hits the
// worker's pipeline cache must leave it able to evaluate again.
bool run_worker_load_recovery_test(const std::string &plugin_path) {
    namespace fs = std::filesystem;
    const fs::path worker = fs::path(plugin_path).parent_path() / "halide_profile_guided_worker";
    if (!fs::exists(worker)) {
        std::cout << "[SKIP] worker load recovery: " << worker << " not found\n";
        return true;
    }
    Var x("x");
    Func f("worker_recovery_f");
    f(x) = x * 2;
    const std::string hlpipe =
        (fs::temp_directory_path() / ("pgas_worker_recovery_" + std::to_string(getpid()) + ".hlpipe")).string();
    try {
        serialize_pipeline(Pipeline(f), hlpipe);
    } catch (const Halide::Error &) {
        std::cout << "[SKIP] worker load recovery: serialization unavailable\n";
        return true;
    }

    int to_child[2], from_child[2];
    if (pipe(to_child) != 0 || pipe(from_child) != 0) {
        std::cerr << "pipe() failed\n";
        return false;
    }
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(to_child[0], STDIN_FILENO);
        dup2(from_child[1], STDOUT_FILENO);
        for (int fd : {to_child[0], to_child[1], from_child[0], from_child[1]}) {
            close(fd);
        }
        execl(worker.c_str(), worker.c_str(), "--serve", static_cast<char *>(nullptr));
        _exit(127);
    }
    close(to_child[0]);
    close(from_child[1]);
    std::signal(SIGPIPE, SIG_IGN);

    auto send = [&](const std::string &cmd, int id, const std::string &payload) {
        const std::string frame = cmd + " " + std::to_string(id) + " " + std::to_string(payload.size()) + "\n" + payload;
        return write(to_child[1], frame.data(), frame.size()) == static_cast<ssize_t>(frame.size());
    };
    auto recv = [&](std::string *cmd, std::string *payload) {
        std::string header;
        char ch = 0;
        while (read(from_child[0], &ch, 1) == 1 && ch != '\n') {
            header.push_back(ch);
        }
        std::istringstream hs(header);
        int id = 0;
        size_t bytes = 0;
        if (!(hs >> *cmd >> id >> bytes)) {
            return false;
        }
        payload->assign(bytes, '\0');
        size_t got = 0;
        while (got < bytes) {
            const ssize_t n = read(from_child[0], &(*payload)[got], bytes - got);
            if (n <= 0) {
                return false;
            }
            got += static_cast<size_t>(n);
        }
        return true;
    };

    bool ok = true;
    std::string cmd, payload;
    auto expect = [&](const char *what, const std::string &want) {
        if (!recv(&cmd, &payload) || cmd != want) {
            std::cerr << "Worker load recovery: expected " << want << " after " << what
                      << ", got '" << cmd << "' " << payload << "\n";
            ok = false;
        }
        return ok;
    };
    if (send("LOAD", 1, hlpipe + "\n") && expect("first LOAD", "LOADED") &&
        send("LOAD", 2, hlpipe + ".missing\n") && expect("bad LOAD", "LOADFAIL") &&
        send("LOAD", 1, hlpipe + "\n") && expect("cached LOAD", "LOADED") &&
        send("EVAL", 3, "") && expect("EVAL", "RESULT")) {
        if (payload.find("No pipeline loaded") != std::string::npos ||
            payload.find("No candidate_tree") == std::string::npos) {
            std::cerr << "Worker load recovery: unexpected EVAL result: " << payload << "\n";
            ok = false;
        }
    }
    send("QUIT", 0, "");
    close(to_child[1]);
    close(from_child[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    fs::remove(hlpipe);
    return ok;
}
#endif

bool run_stencil_and_cache_test(const Target &target) {
    Var x("x"), y("y"), c("c");
    Buffer<float, 3> in(256, 256, 3);
    for (int cc = 0; cc < 3; ++cc) {
        for (int yy = 0; yy < 256; ++yy) {
            for (int xx = 0; xx < 256; ++xx) {
                in(xx, yy, cc) = static_cast<float>((xx * 7 + yy * 13 + cc * 29) % 251) / 251.0f;
            }
        }
    }

    auto make_pipeline = [&]() {
        Func clamped = BoundaryConditions::repeat_edge(in);
        Func s1("s1"), s2("s2"), s3("s3");
        s1(x, y, c) = 0.25f * (clamped(x - 1, y, c) + 2.0f * clamped(x, y, c) + clamped(x + 1, y, c));
        s2(x, y, c) = 0.25f * (s1(x, y - 1, c) + 2.0f * s1(x, y, c) + s1(x, y + 1, c));
        s3(x, y, c) = clamp(1.5f * s1(x, y, c) - 0.5f * s2(x, y, c), 0.0f, 1.0f);
        s3.set_estimates({{0, 256}, {0, 256}, {0, 3}});
        return Pipeline(s3);
    };

    // Reference output (unscheduled).
    Pipeline ref_pipe = make_pipeline();
    Buffer<float, 3> ref_out(256, 256, 3);
    ref_pipe.realize(ref_out, get_jit_target_from_environment());

    std::filesystem::path cache_dir = std::filesystem::temp_directory_path() / "halide_pgas_e2e_cache";
    std::filesystem::remove_all(cache_dir);

    // Cold run using out-of-process worker sandbox.
    Pipeline p_worker = make_pipeline();
    AutoschedulerParams params("ProfileGuided", {
                                                    {"budget_sec", "20"},
                                                    {"num_candidates", "6"},
                                                    {"profile_runs", "2"},
                                                    {"warmup_runs", "1"},
                                                    {"sandbox_mode", "worker"},
                                                    {"cache_dir", cache_dir.string()},
                                                });
    AutoSchedulerResults res1 = p_worker.apply_autoscheduler(target, params);
    if (res1.schedule_source.empty()) {
        std::cerr << "Expected non-empty schedule_source on cold run\n";
        return false;
    }

    Buffer<float, 3> out1(256, 256, 3);
    p_worker.realize(out1, target);
    out1.copy_to_host();

    for (int cc = 0; cc < 3; ++cc) {
        for (int yy = 0; yy < 256; ++yy) {
            for (int xx = 0; xx < 256; ++xx) {
                if (std::abs(out1(xx, yy, cc) - ref_out(xx, yy, cc)) > 1e-4f) {
                    std::cerr << "Mismatch at (" << xx << "," << yy << "," << cc << ")\n";
                    return false;
                }
            }
        }
    }

    // Warm-cache run on a fresh Pipeline: verify schedule is replayed onto in-memory Pipeline!
    Pipeline p_cached = make_pipeline();
    auto t0 = std::chrono::steady_clock::now();
    AutoSchedulerResults res2 = p_cached.apply_autoscheduler(target, params);
    double cache_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    std::cout << "Warm cache hit completed in " << cache_ms << " ms\n";
    if (res2.schedule_source != res1.schedule_source) {
        std::cerr << "Cached schedule_source mismatch\n";
        return false;
    }
    Buffer<float, 3> out2(256, 256, 3);
    p_cached.realize(out2, target);
    out2.copy_to_host();
    for (int cc = 0; cc < 3; ++cc) {
        for (int yy = 0; yy < 256; ++yy) {
            for (int xx = 0; xx < 256; ++xx) {
                if (std::abs(out2(xx, yy, cc) - ref_out(xx, yy, cc)) > 1e-4f) {
                    std::cerr << "Warm-cache output mismatch\n";
                    return false;
                }
            }
        }
    }

    std::filesystem::remove_all(cache_dir);
    return true;
}

bool run_reduction_and_recurrence_motifs(const Target &target) {
    Var x("x"), y("y"), c("c");

    // 1. Reduction + histogram/LUT motif + sequential IIR recurrence motif (in_process mode).
    Buffer<int32_t, 2> in(128, 128);
    for (int yy = 0; yy < 128; ++yy) {
        for (int xx = 0; xx < 128; ++xx) {
            in(xx, yy) = (xx * 3 + yy * 5) % 64;
        }
    }

    auto build_iir = [&]() {
        Func scan("scan");
        scan(x, y) = in(x, y);
        RDom ry(1, 127);
        scan(x, ry) = scan(x, ry) + scan(x, ry - 1) / 2;

        Func out("out");
        out(x, y) = scan(x, y) + 1;
        out.set_estimates({{0, 128}, {0, 128}});
        return Pipeline(out);
    };

    Pipeline ref_p = build_iir();
    Buffer<int32_t, 2> ref_buf(128, 128);
    ref_p.realize(ref_buf, get_jit_target_from_environment());

    Pipeline pgas_p = build_iir();
    AutoschedulerParams params("ProfileGuided", {
                                                    {"budget_sec", "15"},
                                                    {"num_candidates", "6"},
                                                    {"profile_runs", "2"},
                                                    {"warmup_runs", "1"},
                                                    {"sandbox_mode", "in_process"},
                                                });
    pgas_p.apply_autoscheduler(target, params);

    Buffer<int32_t, 2> pgas_buf(128, 128);
    pgas_p.realize(pgas_buf, target);
    pgas_buf.copy_to_host();

    for (int yy = 0; yy < 128; ++yy) {
        for (int xx = 0; xx < 128; ++xx) {
            if (pgas_buf(xx, yy) != ref_buf(xx, yy)) {
                std::cerr << "IIR exact integer mismatch at (" << xx << "," << yy << "): got "
                          << pgas_buf(xx, yy) << ", expected " << ref_buf(xx, yy) << "\n";
                return false;
            }
        }
    }

    // 2. Tuple-valued Func + cross-target offline Roofline fallback check.
    Func tup("tup"), consumer("consumer");
    tup(x, y) = Tuple(x + y, x - y);
    consumer(x, y) = tup(x, y)[0] * 2 + tup(x, y)[1];
    consumer.set_estimates({{0, 256}, {0, 256}});
    Pipeline cross_p(consumer);
    Target cross_target("arm-64-macos");
    AutoSchedulerResults cross_res = cross_p.apply_autoscheduler(
        cross_target, AutoschedulerParams("ProfileGuided", {{"budget_sec", "10"}, {"strict_determinism", "1"}}));
    if (cross_res.schedule_source.empty()) {
        std::cerr << "Expected valid cross-target schedule_source\n";
        return false;
    }

    return true;
}

bool run_partial_and_recursive_refine_test(const Target &target) {
    Var x("x"), y("y"), u_yo("u_yo"), u_yi("u_yi"), u_xi("u_xi");
    Buffer<float, 2> input(160, 160);
    for (int j = 0; j < 160; ++j) {
        for (int i = 0; i < 160; ++i) {
            input(i, j) = std::sin(0.05f * static_cast<float>(i)) +
                          std::cos(0.07f * static_cast<float>(j));
        }
    }

    auto make_dag = [&](Func &s1_out, Func &s2_out, Func &out_out) {
        Func clamped = BoundaryConditions::repeat_edge(input);
        Func s1("s1_part"), s2("s2_part"), out("out_part");
        s1(x, y) = 0.5f * clamped(x, y) + 0.25f * (clamped(x - 1, y) + clamped(x + 1, y));
        s2(x, y) = 0.5f * s1(x, y) + 0.25f * (s1(x, y - 1) + s1(x, y + 1));
        out(x, y) = s2(x, y) * 1.25f + 0.1f;
        out.set_estimates({{0, 160}, {0, 160}});
        s1_out = s1;
        s2_out = s2;
        out_out = out;
        return Pipeline(out);
    };

    Func r1, r2, rout;
    Pipeline ref_p = make_dag(r1, r2, rout);
    r1.compute_root();
    r2.compute_root();
    rout.compute_root();
    Buffer<float, 2> ref_buf(160, 160);
    ref_p.realize(ref_buf, get_jit_target_from_environment());

    // 1. Partial Anchor Mode (`mode=auto` detecting partial schedule on `out_part`).
    Func p1, p2, pout;
    Pipeline part_p = make_dag(p1, p2, pout);
    pout.compute_root()
        .split(y, u_yo, u_yi, 16, TailStrategy::GuardWithIf)
        .split(x, x, u_xi, 8, TailStrategy::ShiftInwards)
        .reorder(u_xi, x, u_yi, u_yo)
        .vectorize(u_xi)
        .parallel(u_yo);

    AutoSchedulerResults part_res = part_p.apply_autoscheduler(
        target,
        AutoschedulerParams("ProfileGuided",
                            {{"budget_sec", "10"},
                             {"num_candidates", "5"},
                             {"profile_runs", "2"},
                             {"warmup_runs", "1"},
                             {"sandbox_mode", "in_process"}}));
    if (part_res.schedule_source.empty()) {
        std::cerr << "Expected non-empty schedule_source in partial mode\n";
        return false;
    }

    // 2. Recursive Refinement Mode (`mode=refine`) invoked directly on the ALREADY-scheduled `part_p`!
    AutoSchedulerResults ref_res = part_p.apply_autoscheduler(
        target,
        AutoschedulerParams("ProfileGuided",
                            {{"mode", "refine"},
                             {"budget_sec", "10"},
                             {"num_candidates", "4"},
                             {"profile_runs", "2"},
                             {"warmup_runs", "1"},
                             {"sandbox_mode", "in_process"}}));
    if (ref_res.schedule_source.empty()) {
        std::cerr << "Expected non-empty schedule_source in recursive refine mode\n";
        return false;
    }

    Buffer<float, 2> got_buf(160, 160);
    part_p.realize(got_buf, target);
    got_buf.copy_to_host();

    for (int j = 0; j < 160; ++j) {
        for (int i = 0; i < 160; ++i) {
            if (std::abs(got_buf(i, j) - ref_buf(i, j)) > 1e-4f) {
                std::cerr << "Partial+Refine mismatch at (" << i << "," << j << "): got "
                          << got_buf(i, j) << ", expected " << ref_buf(i, j) << "\n";
                return false;
            }
        }
    }
    return true;
}

bool run_schedule_json_io_and_rvar_patch_test(const Target &target) {
    Var x("x"), y("y"), c("c"), dx("dx"), dy("dy");
    Buffer<float, 3> in(96, 96, 3);
    for (int cc = 0; cc < 3; ++cc) {
        for (int yy = 0; yy < 96; ++yy) {
            for (int xx = 0; xx < 96; ++xx) {
                in(xx, yy, cc) = static_cast<float>((xx * 13 + yy * 7 + cc * 19) % 181) / 181.0f;
            }
        }
    }

    auto make_patch_pipeline = [&]() {
        Func clamped = BoundaryConditions::repeat_edge(in);
        Func patch_d("patch_d"), patch_b("patch_b"), acc("patch_acc"), out("patch_out");
        patch_d(x, y, dx, dy) = (clamped(x, y, 0) - clamped(x + dx, y + dy, 0)) *
                                (clamped(x, y, 0) - clamped(x + dx, y + dy, 0));
        RDom rp(-1, 3, "rp");
        patch_b(x, y, dx, dy) = 0.0f;
        patch_b(x, y, dx, dy) += patch_d(x + rp, y, dx, dy);

        RDom rs(-1, 3, -1, 3, "rs");
        acc(x, y, c) = 0.0f;
        acc(x, y, c) += (1.0f / (1.0f + patch_b(x, y, rs.x, rs.y))) * clamped(x + rs.x, y + rs.y, c);
        out(x, y, c) = acc(x, y, c) * (1.0f / 9.0f);
        out.set_estimates({{0, 96}, {0, 96}, {0, 3}});
        return Pipeline(out);
    };

    Pipeline ref_p = make_patch_pipeline();
    Buffer<float, 3> ref_out(96, 96, 3);
    ref_p.realize(ref_out, get_jit_target_from_environment());

    std::filesystem::path sched_json =
        std::filesystem::temp_directory_path() / "halide_pgas_e2e_sched.json";
    std::filesystem::remove(sched_json);

    Pipeline p_export = make_patch_pipeline();
    p_export.apply_autoscheduler(
        target,
        AutoschedulerParams("ProfileGuided",
                            {{"budget_sec", "10"},
                             {"num_candidates", "6"},
                             {"profile_runs", "2"},
                             {"warmup_runs", "1"},
                             {"sandbox_mode", "in_process"},
                             {"schedule_out", sched_json.string()}}));
    if (!std::filesystem::exists(sched_json)) {
        std::cerr << "Expected schedule_out JSON file to be written\n";
        return false;
    }

    // Replay exported JSON schedule directly onto a fresh Pipeline without search.
    Pipeline p_import = make_patch_pipeline();
    p_import.apply_autoscheduler(
        target,
        AutoschedulerParams("ProfileGuided", {{"schedule_in", sched_json.string()}}));
    std::filesystem::remove(sched_json);

    Buffer<float, 3> got_out(96, 96, 3);
    p_import.realize(got_out, target);
    got_out.copy_to_host();

    for (int cc = 0; cc < 3; ++cc) {
        for (int yy = 0; yy < 96; ++yy) {
            for (int xx = 0; xx < 96; ++xx) {
                if (std::abs(got_out(xx, yy, cc) - ref_out(xx, yy, cc)) > 1e-4f) {
                    std::cerr << "Schedule JSON replay mismatch at (" << xx << "," << yy << "," << cc << ")\n";
                    return false;
                }
            }
        }
    }
    return true;
}

bool run_isolated_subgraph_wave_worker_test(const Target &target) {
    Var x("x"), y("y"), c("c");
    Buffer<float, 3> in(128, 128, 3);
    for (int cc = 0; cc < 3; ++cc) {
        for (int yy = 0; yy < 128; ++yy) {
            for (int xx = 0; xx < 128; ++xx) {
                in(xx, yy, cc) = static_cast<float>((xx * 11 + yy * 5 + cc * 23) % 199) / 199.0f;
            }
        }
    }

    // Multi-subgraph pipeline with coarse multi-stage grid upsampling (`floor(x / 8.0f)`)
    // exercising Extension 3 + Extension 5 (synthetic boundary isolation & parallel wave workers).
    auto make_multi_sg = [&]() {
        RDom rk(0, 3, "rk");
        Func grid("coarse_grid"), refined("refined"), out("multi_sg_out");
        grid(x, y, c) = 0.0f;
        grid(x, y, c) += in(clamp(x * 8 + rk, 0, 127), clamp(y * 8, 0, 127), c) * (1.0f / 3.0f);

        Expr gx = clamp(cast<int>(floor(cast<float>(x) / 8.0f)), 0, 14);
        Expr gy = clamp(cast<int>(floor(cast<float>(y) / 8.0f)), 0, 14);
        refined(x, y, c) = 0.5f * (grid(gx, gy, c) + grid(gx + 1, gy + 1, c)) + in(x, y, c) * 0.25f;
        out(x, y, c) = clamp(refined(x, y, c), 0.0f, 1.0f);
        out.set_estimates({{0, 128}, {0, 128}, {0, 3}});
        return Pipeline(out);
    };

    Pipeline ref_p = make_multi_sg();
    Buffer<float, 3> ref_out(128, 128, 3);
    ref_p.realize(ref_out, get_jit_target_from_environment());

    const auto rep_path = std::filesystem::temp_directory_path() / "pgas_e2e_decision_report.json";
    std::error_code ec;
    std::filesystem::remove(rep_path, ec);

    Pipeline p_sched = make_multi_sg();
    AutoSchedulerResults res = p_sched.apply_autoscheduler(
        target,
        AutoschedulerParams("ProfileGuided",
                            {{"budget_sec", "15"},
                             {"num_candidates", "6"},
                             {"profile_runs", "2"},
                             {"warmup_runs", "1"},
                             {"sandbox_mode", "worker"},
                             {"report_out", rep_path.string()}}));
    if (res.schedule_source.empty()) {
        std::cerr << "Expected non-empty schedule_source on multi-subgraph wave worker test\n";
        return false;
    }

    {
        std::ifstream rfs(rep_path);
        std::string rtxt((std::istreambuf_iterator<char>(rfs)), std::istreambuf_iterator<char>());
        std::filesystem::remove(rep_path, ec);
        if (rtxt.find("\"schema_version\": 1") == std::string::npos ||
            rtxt.find("\"phases\":") == std::string::npos ||
            rtxt.find("\"subgraphs\":") == std::string::npos ||
            rtxt.find("\"winner_funcs\":") == std::string::npos) {
            std::cerr << "Missing expected sections in decision report JSON\n";
            return false;
        }
    }

    Buffer<float, 3> got_out(128, 128, 3);
    p_sched.realize(got_out, target);
    got_out.copy_to_host();

    for (int cc = 0; cc < 3; ++cc) {
        for (int yy = 0; yy < 128; ++yy) {
            for (int xx = 0; xx < 128; ++xx) {
                if (std::abs(got_out(xx, yy, cc) - ref_out(xx, yy, cc)) > 1e-4f) {
                    std::cerr << "Multi-subgraph wave worker mismatch at ("
                              << xx << "," << yy << "," << cc << ")\n";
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
        std::cerr << "Usage: " << argv[0] << " <autoschedule_profileguided_plugin>\n";
        return 1;
    }

    try {
        load_plugin(argv[1]);
        Target target = get_jit_target_from_environment();

#ifndef _WIN32
        if (!run_worker_load_recovery_test(argv[1])) {
            return 1;
        }
#endif
        if (!run_stencil_and_cache_test(target)) {
            return 1;
        }
        if (!run_reduction_and_recurrence_motifs(target)) {
            return 1;
        }
        if (!run_partial_and_recursive_refine_test(target)) {
            return 1;
        }
        if (!run_schedule_json_io_and_rvar_patch_test(target)) {
            return 1;
        }
        if (!run_isolated_subgraph_wave_worker_test(target)) {
            return 1;
        }
    } catch (const std::exception &e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return 1;
    }

    std::cout << "Success!\n";
    return 0;
}
