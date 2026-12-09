// Plugin side of candidate evaluation: routes a batch of candidates to the remote exec hook, the
// persistent worker pool, or in-process evaluation.

#include "SandboxedRunner.h"

#include "ASLog.h"
#include "PipelineIO.h"
#include "RemoteHook.h"
#include "WorkerPool.h"
#include "WorkerRequest.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

namespace fs = std::filesystem;

bool try_read_text_file(const std::string &path, std::string *out) {
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
        return false;
    }
    *out = ss.str();
    return true;
}


// -----------------------------------------------------------------------------
// Out-of-process worker location, request serialization, and process execution
// -----------------------------------------------------------------------------

std::string get_plugin_directory() {
#ifdef _WIN32
    HMODULE hm = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&get_plugin_directory),
                           &hm) &&
        hm != nullptr) {
        char buf[4096];
        DWORD len = GetModuleFileNameA(hm, buf, static_cast<DWORD>(sizeof(buf)));
        if (len > 0 && len < sizeof(buf)) {
            fs::path p(std::string(buf, len));
            return p.parent_path().string();
        }
    }
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void *>(&get_plugin_directory), &info) != 0 &&
        info.dli_fname != nullptr) {
        fs::path p(info.dli_fname);
        return p.parent_path().string();
    }
#endif
    return "";
}

std::string get_host_executable_directory() {
#ifdef _WIN32
    char buf[4096];
    DWORD len = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (len > 0 && len < sizeof(buf)) {
        return fs::path(std::string(buf, len)).parent_path().string();
    }
#endif
    std::string prog = running_program_name();
    if (!prog.empty()) {
        return fs::path(prog).parent_path().string();
    }
    return "";
}

std::string locate_worker_executable(const Options &options) {
#ifdef _WIN32
    constexpr const char *kWorkerExe = "halide_profile_guided_worker.exe";
#else
    constexpr const char *kWorkerExe = "halide_profile_guided_worker";
#endif

    auto check_candidate = [](const fs::path &p) -> std::string {
        std::error_code ec;
        if (!p.empty() && fs::exists(p, ec) && !fs::is_directory(p, ec)) {
            return p.lexically_normal().string();
        }
        return "";
    };

    if (!options.worker_path.empty()) {
        std::string found = check_candidate(fs::path(options.worker_path));
        if (!found.empty()) {
            return found;
        }
    }

    std::string env_worker = get_env_variable("HL_PROFILE_GUIDED_WORKER");
    if (!env_worker.empty()) {
        std::string found = check_candidate(fs::path(env_worker));
        if (!found.empty()) {
            return found;
        }
    }

    const std::string plugin_dir_str = get_plugin_directory();
    if (!plugin_dir_str.empty()) {
        const fs::path pdir(plugin_dir_str);
        const std::string leaf = pdir.filename().string();

        const std::vector<fs::path> search_paths = {
            pdir / kWorkerExe,
            pdir / ".." / "bin" / kWorkerExe,
            pdir / ".." / ".." / "bin" / kWorkerExe,
            pdir / ".." / ".." / ".." / "bin" / kWorkerExe,
            pdir / ".." / ".." / ".." / ".." / "bin" / leaf / kWorkerExe,
        };
        for (const fs::path &cand : search_paths) {
            std::string found = check_candidate(cand);
            if (!found.empty()) {
                return found;
            }
        }
    }

    const std::string exe_dir_str = get_host_executable_directory();
    if (!exe_dir_str.empty()) {
        const fs::path edir(exe_dir_str);
        for (const fs::path &cand : {edir / kWorkerExe, edir / ".." / "bin" / kWorkerExe}) {
            std::string found = check_candidate(cand);
            if (!found.empty()) {
                return found;
            }
        }
    }

    return check_candidate(fs::current_path() / kWorkerExe);
}

struct ScopedTempFile {
    std::string path;

    ScopedTempFile(const std::string &prefix, const std::string &suffix)
        : path(file_make_temp(prefix, suffix)) {
    }

    ~ScopedTempFile() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove(fs::path(path), ec);
        }
    }

    ScopedTempFile(const ScopedTempFile &) = delete;
    ScopedTempFile &operator=(const ScopedTempFile &) = delete;
};
// Evaluates `candidates` sequentially in process, re-inferring shared input bounds if any candidate halo overflows.
void evaluate_batch_in_process(const Pipeline &pipeline,
                               const std::vector<ScheduleTree> &candidates,
                               const FuncGraphInfo &dag,
                               const Target &target,
                               const HardwareProfile &hw,
                               const Options &options,
                               bool collect_profile_counters,
                               int isolated_subgraph_id,
                               BudgetTimer &batch_timer,
                               std::vector<CandidateRunResult> *results) {
    ScopedParameterBindings shared_guard(pipeline);
    const bool share_full_inputs = (isolated_subgraph_id < 0);

    for (size_t i = 0; i < candidates.size(); ++i) {
        if (batch_timer.expired(0.15)) {
            (*results)[i].succeeded = false;
            (*results)[i].timed_out = true;
            (*results)[i].error_message = "Batch budget expired";
            continue;
        }
        (*results)[i] = evaluate_candidate_in_process(
            pipeline, candidates[i], dag, target, hw, options,
            collect_profile_counters, isolated_subgraph_id,
            /*reuse_bound_inputs=*/share_full_inputs);
        if (!(*results)[i].succeeded && share_full_inputs &&
            is_input_bounds_error_text((*results)[i].error_message)) {
            shared_guard.restore();
            shared_guard = ScopedParameterBindings(pipeline);
            (*results)[i] = evaluate_candidate_in_process(
                pipeline, candidates[i], dag, target, hw, options,
                collect_profile_counters, isolated_subgraph_id,
                /*reuse_bound_inputs=*/true);
        }
    }
}

// Evaluates `candidates` sequentially through `options.exec_hook` under `batch_timer`.
void evaluate_batch_via_remote_hook(const Pipeline &pipeline,
                                    const std::vector<ScheduleTree> &candidates,
                                    const Target &target,
                                    const Options &options,
                                    bool collect_profile_counters,
                                    BudgetTimer &batch_timer,
                                    std::vector<CandidateRunResult> *results) {
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (batch_timer.expired(0.2)) {
            (*results)[i].timed_out = true;
            (*results)[i].error_message = "Batch budget expired";
            continue;
        }
        (*results)[i] = evaluate_candidate_via_remote_hook(
            pipeline, candidates[i], target, options,
            collect_profile_counters, batch_timer.remaining_sec());
    }
}

}  // namespace

int effective_compile_workers(const Options &options, const HardwareProfile &hw, const Target &target) {
    const int phys_cores = hw.core_topology.performance_cores > 0 ? hw.core_topology.performance_cores : 4;
    const int cap = (std::max)(1, phys_cores / 2);
    const int requested = options.tuning.search.parallel_compile_workers;
    if (requested <= 0) {
        return target.has_gpu_feature() ? cap : (std::max)(1, phys_cores / 4);
    }
    return (std::min)(requested, cap);
}

// -----------------------------------------------------------------------------
// Top-level candidate evaluation dispatchers (RemoteHook / Worker / InProcess)
// -----------------------------------------------------------------------------

CandidateRunResult evaluate_candidate(const Pipeline &pipeline,
                                      const ScheduleTree &candidate,
                                      const FuncGraphInfo &dag,
                                      const Target &target,
                                      const HardwareProfile &hw,
                                      const Options &options,
                                      bool collect_profile_counters,
                                      double timeout_sec,
                                      int isolated_subgraph_id) {
    return evaluate_candidates_batch(pipeline, {candidate}, dag, target, hw, options,
                                     collect_profile_counters, timeout_sec, isolated_subgraph_id)[0];
}

std::vector<CandidateRunResult> evaluate_candidates_batch(
    const Pipeline &pipeline,
    const std::vector<ScheduleTree> &candidates,
    const FuncGraphInfo &dag,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
    bool collect_profile_counters,
    double total_timeout_sec,
    int isolated_subgraph_id,
    bool enforce_batch_hard_cap) {
    std::vector<CandidateRunResult> results(candidates.size());
    if (candidates.empty()) {
        return results;
    }

    BudgetTimer batch_timer((std::max)(0.5, total_timeout_sec));

    if (!options.exec_hook.empty()) {
        evaluate_batch_via_remote_hook(
            pipeline, candidates, target, options,
            collect_profile_counters, batch_timer, &results);
        return results;
    }

    if (options.sandbox_mode == SandboxMode::InProcess) {
        evaluate_batch_in_process(
            pipeline, candidates, dag, target, hw, options,
            collect_profile_counters, isolated_subgraph_id, batch_timer, &results);
        return results;
    }

    std::string jit_reason;
    if (!can_host_jit_execute(target, &jit_reason)) {
        for (auto &r : results) {
            r.error_message = jit_reason;
        }
        return results;
    }

    const std::string worker_bin = locate_worker_executable(options);
    if (worker_bin.empty()) {
        evaluate_batch_in_process(
            pipeline, candidates, dag, target, hw, options,
            collect_profile_counters, isolated_subgraph_id, batch_timer, &results);
        return results;
    }

    try {
        Pipeline iso_pipe;
        FuncGraphInfo iso_dag;
        std::vector<ImageParam> iso_boundary_params;
        std::map<std::string, std::string> iso_stand_in_to_orig;
        std::vector<ScheduleTree> iso_candidates;
        int eff_iso_id = isolated_subgraph_id;

        if (isolated_subgraph_id >= 0 && options.tuning.search.enable_isolated_subgraph_eval) {
            Target clean_tgt = (target.has_unknowns() ? get_host_target() : target)
                                   .without_feature(Target::NoRuntime)
                                   .without_feature(Target::Profile);
            Pipeline cloned_src = clone_unscheduled_pipeline(pipeline);
            ScheduleTree dummy_sub_tree;
            if (try_build_isolated_subpipeline(
                    cloned_src, dag, candidates[0], isolated_subgraph_id, clean_tgt, hw, options.tuning,
                    &iso_pipe, &iso_dag, &dummy_sub_tree, &iso_boundary_params, &iso_stand_in_to_orig)) {
                iso_candidates.reserve(candidates.size());
                bool all_remapped = true;
                for (const ScheduleTree &c_tree : candidates) {
                    ScheduleTree mapped;
                    if (!remap_candidate_to_isolated_subgraph(iso_dag, iso_stand_in_to_orig, c_tree, &mapped)) {
                        aslog(2) << "ProfileGuided [Iso]: remap failed for subgraph " << isolated_subgraph_id << "\n";
                        all_remapped = false;
                        break;
                    }
                    iso_candidates.push_back(std::move(mapped));
                }
                if (all_remapped) {
                    eff_iso_id = -1;
                } else {
                    iso_candidates.clear();
                }
            } else {
                aslog(2) << "ProfileGuided [Iso]: try_build_isolated_subpipeline failed for subgraph "
                         << isolated_subgraph_id << "\n";
            }
        }

        const Pipeline &serial_pipe = iso_candidates.empty() ? pipeline : iso_pipe;
        const std::vector<ScheduleTree> &active_cands = iso_candidates.empty() ? candidates : iso_candidates;

        ScopedTempFile hlpipe_file("pgas_bpipe_", ".hlpipe");
        std::map<std::string, Parameter> ext_params;
        Halide::serialize_pipeline(serial_pipe, hlpipe_file.path, ext_params);

        WorkerRequest request;
        request.target = target;
        request.hw = hw;
        request.options = options;
        request.collect_profile_counters = collect_profile_counters;
        request.isolated_subgraph_id = eff_iso_id;
        request.param_records = encode_parameter_records(ext_params);

        WorkerPoolBatch batch;
        batch.hlpipe_path = hlpipe_file.path;
        batch.requests.reserve(active_cands.size());
        for (const ScheduleTree &cand : active_cands) {
            request.candidate = cand;
            batch.requests.push_back(encode_worker_request(request));
        }
        {
            std::string identity;
            try_read_text_file(hlpipe_file.path, &identity);
            identity += request.param_records + target.to_string() + hw.to_json();
            batch.pipeline_key = std::hash<std::string>{}(identity) | 1;  // 0 means "nothing loaded"
        }

        // Compile up to half the physical cores' worth of candidates at once; each worker is
        // single-threaded while compiling, and timing never overlaps compilation.
        WorkerPoolConfig pool_config;
        pool_config.worker_bin = worker_bin;
        pool_config.num_workers = effective_compile_workers(options, hw, target);
        pool_config.memory_limit_bytes = options.memory_limit_bytes;
        pool_config.exec_timeout_sec = options.tuning.search.worker_per_cand_max_sec;

        std::optional<std::vector<CandidateRunResult>> pooled =
            evaluate_on_worker_pool(pool_config, batch, batch_timer.remaining_sec(), enforce_batch_hard_cap);
        if (pooled.has_value()) {
            return std::move(*pooled);
        }
        aslog(1) << "ProfileGuided: could not start halide_profile_guided_worker; evaluating in process.\n";
        evaluate_batch_in_process(
            pipeline, candidates, dag, target, hw, options,
            collect_profile_counters, isolated_subgraph_id, batch_timer, &results);
        return results;
    } catch (const Halide::Error &e) {
        // Includes serialize_pipeline() failing in WITH_SERIALIZATION=OFF builds.
        aslog(1) << "ProfileGuided: worker batch setup failed (" << e.what() << "); evaluating in process.\n";
    } catch (const std::exception &e) {
        aslog(1) << "ProfileGuided: worker batch setup failed (" << e.what() << "); evaluating in process.\n";
    } catch (...) {
        aslog(1) << "ProfileGuided: worker batch setup failed (unknown exception); evaluating in process.\n";
    }
    evaluate_batch_in_process(
        pipeline, candidates, dag, target, hw, options,
        collect_profile_counters, isolated_subgraph_id, batch_timer, &results);
    return results;
}


}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
