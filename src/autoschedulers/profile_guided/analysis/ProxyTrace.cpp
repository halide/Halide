#include "analysis/ProxyTrace.h"

#include "runner/Bindings.h"

#include "ASLog.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// The first trace attempt materializes Funcs up to this size at root: structural cuts, Funcs
// with several consumers, and every `kTraceRootStride`-th Func.
constexpr int64_t kMaxTraceRootBytes = int64_t(64) << 20;
constexpr int kTraceRootStride = 6;

struct FuncTraceAccumulator {
    uint64_t loads = 0;
    uint64_t stores = 0;
    std::vector<int64_t> min_coord;
    std::vector<int64_t> max_coord;
    bool has_prev_load = false;
    std::vector<int32_t> prev_load_coord;
    uint64_t stride_sum = 0;
    uint64_t stride_samples = 0;
    uint64_t non_monotonic_steps = 0;
    uint64_t same_outer_steps = 0;

    void expand_coords(int dims, int d, int64_t cmin, int64_t cmax) {
        if (static_cast<int>(min_coord.size()) < dims) {
            min_coord.resize(dims, std::numeric_limits<int64_t>::max());
            max_coord.resize(dims, std::numeric_limits<int64_t>::min());
        }
        min_coord[d] = std::min(min_coord[d], cmin);
        max_coord[d] = std::max(max_coord[d], cmax);
    }
};

struct ProxyTraceJITContext : JITUserContext {
    std::mutex mutex;
    uint64_t max_events = 5000000ULL;
    std::atomic<uint64_t> event_count{0};
    std::atomic<int32_t> next_id{1};
    std::atomic<bool> hit_event_cap{false};
    std::atomic<bool> had_runtime_error{false};
    std::string error_message;
    std::unordered_map<std::string, FuncTraceAccumulator> accumulators;

    static void error_cb(JITUserContext *ucon, const char *msg) {
        if (!ucon) {
            return;
        }
        auto *self = static_cast<ProxyTraceJITContext *>(ucon);
        if (self->hit_event_cap.load(std::memory_order_relaxed)) {
            return;  // Expected termination triggered by event cap.
        }
        self->had_runtime_error.store(true, std::memory_order_relaxed);
        if (msg) {
            std::scoped_lock<std::mutex> lock(self->mutex);
            self->error_message += msg;
        }
    }

    static int32_t trace_cb(JITUserContext *ucon, const halide_trace_event_t *ev) {
        if (!ucon || !ev) {
            return 0;
        }
        auto *self = static_cast<ProxyTraceJITContext *>(ucon);
        uint64_t cur = self->event_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (cur > self->max_events) {
            self->hit_event_cap.store(true, std::memory_order_relaxed);
            return halide_error_code_trace_failed;
        }

        int32_t id = self->next_id.fetch_add(1, std::memory_order_relaxed);
        if (id <= 0) {
            id = 1;
        }

        if (!ev->func || ev->func[0] == '\0') {
            return id;
        }

        if (ev->event != halide_trace_load &&
            ev->event != halide_trace_store &&
            ev->event != halide_trace_begin_realization &&
            ev->event != halide_trace_bounds_required) {
            return id;
        }

        std::scoped_lock<std::mutex> lock(self->mutex);
        FuncTraceAccumulator &acc = self->accumulators[ev->func];

        if (ev->event == halide_trace_begin_realization ||
            ev->event == halide_trace_bounds_required) {
            if (ev->coordinates && ev->dimensions >= 2) {
                int spatial_dims = ev->dimensions / 2;
                for (int d = 0; d < spatial_dims; ++d) {
                    int64_t rmin = ev->coordinates[2 * d];
                    int64_t rext = ev->coordinates[2 * d + 1];
                    if (rext > 0) {
                        acc.expand_coords(spatial_dims, d, rmin, rmin + rext - 1);
                    }
                }
            }
            return id;
        }

        const int lanes = std::max<int32_t>(1, ev->lanes);
        const int spatial_dims = (ev->coordinates && ev->dimensions > 0) ? (ev->dimensions / lanes) : 0;

        if (ev->event == halide_trace_store) {
            acc.stores += static_cast<uint64_t>(lanes);
            for (int d = 0; d < spatial_dims; ++d) {
                for (int l = 0; l < lanes; ++l) {
                    int64_t c = ev->coordinates[d * lanes + l];
                    acc.expand_coords(spatial_dims, d, c, c);
                }
            }
        } else if (ev->event == halide_trace_load) {
            acc.loads += static_cast<uint64_t>(lanes);
            for (int d = 0; d < spatial_dims; ++d) {
                for (int l = 0; l < lanes; ++l) {
                    int64_t c = ev->coordinates[d * lanes + l];
                    acc.expand_coords(spatial_dims, d, c, c);
                }
            }
            if (spatial_dims >= 1) {
                if (lanes > 1) {
                    int64_t lane_delta = std::abs(static_cast<int64_t>(ev->coordinates[1]) -
                                                  static_cast<int64_t>(ev->coordinates[0]));
                    if (lane_delta > 0 && lane_delta <= 4096) {
                        acc.stride_sum += static_cast<uint64_t>(lane_delta);
                        acc.stride_samples += 1;
                    }
                } else {
                    if (acc.has_prev_load && static_cast<int>(acc.prev_load_coord.size()) == spatial_dims) {
                        bool same_outer = true;
                        for (int d = 1; d < spatial_dims; ++d) {
                            if (ev->coordinates[d] != acc.prev_load_coord[d]) {
                                same_outer = false;
                                break;
                            }
                        }
                        if (same_outer) {
                            int64_t delta0 = static_cast<int64_t>(ev->coordinates[0]) -
                                             static_cast<int64_t>(acc.prev_load_coord[0]);
                            acc.same_outer_steps += 1;
                            if (delta0 != 0 && std::abs(delta0) <= 4096) {
                                acc.stride_sum += static_cast<uint64_t>(std::abs(delta0));
                                acc.stride_samples += 1;
                            }
                            if (delta0 < -8 || std::abs(delta0) > 32) {
                                acc.non_monotonic_steps += 1;
                            }
                        }
                    } else {
                        acc.prev_load_coord.resize(spatial_dims);
                        acc.has_prev_load = true;
                    }
                    for (int d = 0; d < spatial_dims; ++d) {
                        acc.prev_load_coord[d] = ev->coordinates[d];
                    }
                }
            }
        }

        return id;
    }
};

bool has_unbounded_gather_consumer(const FuncGraphInfo &dag, int node_idx) {
    const FuncNode &node = dag.nodes[node_idx];
    if (!node.func.schedule().bounds().empty()) {
        return false;
    }
    for (const std::string &cname : node.consumers) {
        const FuncNode *cnode = dag.find_node(cname);
        if (!cnode) {
            continue;
        }
        for (const EdgeFootprint &ef : cnode->incoming_edges) {
            if (ef.producer_name == node.name && ef.has_data_dependent_gather) {
                return true;
            }
        }
    }
    return false;
}

// Summarizes raw per-Func trace accumulators into `report` and refines dynamic LUT/histogram
// root bounds in `dag`.
void finalize_proxy_trace_summaries(const Pipeline &pipeline,
                                    const ProxyTraceJITContext &ctx,
                                    FuncGraphInfo &dag,
                                    TraceReport &report) {
    report.trace_succeeded = true;
    for (const auto &[fname, acc] : ctx.accumulators) {
        FuncTraceSummary summary;
        const size_t num_dims = acc.min_coord.size();
        summary.observed_min.resize(num_dims, 0);
        summary.observed_extent.resize(num_dims, 1);
        for (size_t d = 0; d < num_dims; ++d) {
            if (acc.max_coord[d] >= acc.min_coord[d]) {
                summary.observed_min[d] = acc.min_coord[d];
                summary.observed_extent[d] = acc.max_coord[d] - acc.min_coord[d] + 1;
            }
        }

        summary.empirical_reuse_per_store =
            (acc.stores > 0) ? (static_cast<double>(acc.loads) / static_cast<double>(acc.stores)) : 1.0;
        summary.inner_load_stride_abs =
            (acc.stride_samples > 0) ?
                std::max(1, static_cast<int>((acc.stride_sum + acc.stride_samples / 2) / acc.stride_samples)) :
                1;
        summary.has_non_monotonic_access =
            (acc.non_monotonic_steps > 0 &&
             acc.non_monotonic_steps * 8 >= std::max<uint64_t>(1, acc.same_outer_steps));

        report.func_summaries[fname] = summary;
    }

    bool proxy_matches_full_scale = false;
    if (!pipeline.outputs().empty()) {
        const FuncNode *out0 = dag.find_node(pipeline.outputs()[0].name());
        if (out0 && out0->root_bounds.size() == report.proxy_output_extents.size()) {
            proxy_matches_full_scale = true;
            for (size_t d = 0; d < out0->root_bounds.size(); ++d) {
                if (out0->root_bounds[d].extent_est != report.proxy_output_extents[d]) {
                    proxy_matches_full_scale = false;
                    break;
                }
            }
        }
    }

    for (FuncNode &node : dag.nodes) {
        auto sit = report.func_summaries.find(node.name);
        if (sit == report.func_summaries.end()) {
            continue;
        }
        const FuncTraceSummary &sum = sit->second;
        const bool is_gather_lut = (node.cut_reason == CutReason::DataDependentGather ||
                                    node.cut_reason == CutReason::HistogramScatter);
        if ((!proxy_matches_full_scale && !is_gather_lut) ||
            sum.observed_extent.size() != node.root_bounds.size()) {
            continue;
        }

        bool updated = false;
        for (size_t d = 0; d < node.root_bounds.size(); ++d) {
            if (!node.root_bounds[d].is_constant && sum.observed_extent[d] > 0) {
                node.root_bounds[d].min_est = sum.observed_min[d];
                node.root_bounds[d].extent_est = sum.observed_extent[d];
                updated = true;
            }
        }
        if (updated) {
            for (StageAnalysis &sa : node.stages) {
                for (size_t pd = 0; pd < sa.pure_dims.size(); ++pd) {
                    DimBound &sdb = sa.pure_dims[pd];
                    if (sdb.is_constant) {
                        continue;
                    }
                    for (const DimBound &rdb : node.root_bounds) {
                        if (rdb.var == sdb.var) {
                            sdb.min_est = rdb.min_est;
                            sdb.extent_est = rdb.extent_est;
                            break;
                        }
                    }
                }
            }
            int64_t pts = 1;
            for (const DimBound &db : node.root_bounds) {
                pts *= std::max<int64_t>(1, db.extent_est);
            }
            node.estimated_root_points = std::max<int64_t>(1, pts);
            node.estimated_root_bytes = std::max<int64_t>(
                node.bytes_per_point, node.estimated_root_points * node.bytes_per_point);
        }
    }
}

}  // namespace

TraceReport run_proxy_trace(const Pipeline &pipeline,
                            const Options &options,
                            FuncGraphInfo &dag) {
    TraceReport report;
    if (!pipeline.defined() || dag.nodes.empty()) {
        return report;
    }

    Target host = get_host_target();
    if (host.has_unknowns() || !host.supported()) {
        aslog(1) << "ProfileGuided: host target does not support JIT proxy tracing; skipping Phase 1 trace.\n";
        return report;
    }

    host = host.without_feature(Target::NoBoundsQuery)
               .without_feature(Target::NoRuntime)
               .without_feature(Target::Profile)
               .without_feature(Target::ProfileByTimer);

    Target trace_target = host.with_feature(Target::TraceRealizations)
                              .with_feature(Target::TraceBoundsRequired);

    auto execute_trace_attempt = [&](bool materialize_all_safe_funcs, ProxyTraceJITContext &ctx) -> bool {
        ScopedParameterBindings param_guard(pipeline);
        Pipeline cloned = clone_unscheduled_pipeline(pipeline);

        const int num_nodes = static_cast<int>(dag.nodes.size());
        for (int i = 0; i < num_nodes; ++i) {
            const FuncNode &node = dag.nodes[i];
            if (node.is_output || node.is_extern) {
                continue;
            }
            const bool should_root = materialize_all_safe_funcs ?
                                         (node.estimated_root_bytes <= kMaxTraceRootBytes &&
                                          !has_unbounded_gather_consumer(dag, i) &&
                                          (node.is_structural_cut || node.consumers.size() >= 2 ||
                                           (i % kTraceRootStride == 0))) :
                                         (node.is_structural_cut && !has_unbounded_gather_consumer(dag, i));
            if (should_root) {
                cloned.get_func(static_cast<size_t>(i)).compute_root();
            }
        }

        PreparedPipelineIO io = prepare_pipeline_io(cloned, dag, host, options, /*use_proxy_scale=*/true);
        if (io.output_buffers.empty()) {
            return false;
        }

        report.proxy_output_extents.clear();
        const Buffer<> &primary_out = io.output_buffers.front();
        for (int d = 0; d < primary_out.dimensions(); ++d) {
            report.proxy_output_extents.push_back(primary_out.dim(d).extent());
        }

        cloned.trace_pipeline();

        JITHandlers handlers;
        handlers.custom_print = &quiet_jit_print;
        handlers.custom_error = &ProxyTraceJITContext::error_cb;
        handlers.custom_trace = &ProxyTraceJITContext::trace_cb;
        cloned.jit_handlers() = handlers;
        ctx.handlers = handlers;

        cloned.realize(&ctx, Realization(io.output_buffers), trace_target);
        return !ctx.had_runtime_error.load(std::memory_order_relaxed);
    };

    ProxyTraceJITContext ctx;
    ctx.max_events = options.tuning.func_graph.max_proxy_trace_events;
    bool ok = false;
    try {
        ok = execute_trace_attempt(/*materialize_all_safe_funcs=*/true, ctx);
    } catch (const std::exception &e) {
        aslog(1) << "ProfileGuided: full-materialized proxy trace retrying (" << e.what() << ")\n";
    } catch (...) {
    }

    if (!ok) {
        ProxyTraceJITContext retry_ctx;
        try {
            ok = execute_trace_attempt(/*materialize_all_safe_funcs=*/false, retry_ctx);
            if (ok) {
                ctx.accumulators = std::move(retry_ctx.accumulators);
                ctx.hit_event_cap.store(retry_ctx.hit_event_cap.load());
            } else {
                aslog(1) << "ProfileGuided: proxy trace failed (" << retry_ctx.error_message << ")\n";
            }
        } catch (const std::exception &e) {
            aslog(1) << "ProfileGuided: proxy trace skipped (" << e.what() << ")\n";
        } catch (...) {
            aslog(1) << "ProfileGuided: proxy trace skipped (unknown exception)\n";
        }
    }

    if (!ok) {
        report.trace_succeeded = false;
        return report;
    }

    finalize_proxy_trace_summaries(pipeline, ctx, dag, report);
    aslog(1) << "ProfileGuided: proxy trace succeeded (" << report.func_summaries.size()
             << " funcs traced" << (ctx.hit_event_cap.load() ? ", capped at 5M events" : "")
             << ")\n";
    return report;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
