#include "WorkModel.h"

#include "JsonParser.h"
#include "SaturatingMath.h"

#include <algorithm>
#include <fstream>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

int64_t domain_points(const std::vector<DimBound> &dims) {
    int64_t points = 1;
    for (const DimBound &d : dims) {
        points = saturating_mul_i64(points, (std::max)(int64_t{1}, d.extent_est));
    }
    return points;
}

// The pure stage covers the Func's whole estimated region; an update covers the pure dims its
// LHS iterates times its reduction domain.
int64_t stage_points(const FuncNode &node, const StageAnalysis &sa) {
    return saturating_mul_i64(sa.is_pure ? domain_points(node.root_bounds) : domain_points(sa.pure_dims),
                              domain_points(sa.rvars));
}

int64_t estimated_buffer_bytes(const Argument &arg) {
    const Region &region = arg.argument_estimates.buffer_estimates;
    if (region.empty() || static_cast<int>(region.size()) != arg.dimensions) {
        return 0;
    }
    int64_t points = 1;
    for (const Range &r : region) {
        const std::optional<int64_t> extent = as_const_int(r.extent);
        if (!extent) {
            return 0;
        }
        points = saturating_mul_i64(points, (std::max)(int64_t{1}, *extent));
    }
    return saturating_mul_i64(points, arg.type.bytes());
}

}  // namespace

PipelineWork compute_pipeline_work(const FuncGraphInfo &dag) {
    PipelineWork work;
    for (const FuncNode &node : dag.nodes) {
        if (node.is_extern || (node.is_wrapper && node.producers.empty())) {
            continue;
        }
        for (const StageAnalysis &sa : node.stages) {
            StageWork sw;
            sw.func_name = node.name;
            sw.stage_index = sa.stage_index;
            sw.points = stage_points(node, sa);
            sw.ops_per_point = sa.ops;
            work.float_ops += saturating_mul_i64(sw.points, sa.ops.float_ops);
            work.int_ops += saturating_mul_i64(sw.points, sa.ops.int_ops);
            work.narrow_ops += saturating_mul_i64(sw.points, sa.ops.narrow_ops);
            work.transcendental_ops += saturating_mul_i64(sw.points, sa.ops.transcendental_ops);
            work.stages.push_back(std::move(sw));
        }
        if (node.is_output) {
            work.output_bytes += saturating_mul_i64(node.estimated_root_points, node.bytes_per_point);
        }
        for (const EdgeFootprint &e : node.incoming_edges) {
            const FuncNode *producer = dag.find_node(e.producer_name);
            if (producer == nullptr ||
                std::find(e.data_dependent_dims.begin(), e.data_dependent_dims.end(), true) ==
                    e.data_dependent_dims.end()) {
                continue;
            }
            int64_t per_consumer_point = 1;
            for (size_t d = 0; d < e.data_dependent_dims.size(); ++d) {
                if (e.data_dependent_dims[d]) {
                    per_consumer_point =
                        saturating_mul_i64(per_consumer_point, (std::max)(1, e.distinct_index_exprs_per_dim[d]));
                }
            }
            int64_t consumer_points = node.estimated_root_points;
            if (e.consumer_stage < static_cast<int>(node.stages.size()) &&
                !node.stages[e.consumer_stage].is_pure) {
                consumer_points = stage_points(node, node.stages[e.consumer_stage]);
            }
            GatherWork g;
            g.producer = producer->name;
            g.consumer = node.name;
            g.points_at_root = producer->estimated_root_points;
            g.points_if_recomputed = saturating_mul_i64(consumer_points, per_consumer_point);
            work.gathers.push_back(std::move(g));
        }
    }
    for (const Argument &arg : dag.inferred_args) {
        if (arg.is_buffer()) {
            work.input_bytes += estimated_buffer_bytes(arg);
        }
    }
    return work;
}

void save_pipeline_work_json(const PipelineWork &work, const std::string &path) {
    using Layout = JsonWriter::Layout;
    JsonWriter w;
    w.begin_object()
        .field("input_bytes", work.input_bytes)
        .field("output_bytes", work.output_bytes)
        .field("float_ops", work.float_ops)
        .field("int_ops", work.int_ops)
        .field("narrow_ops", work.narrow_ops)
        .field("transcendental_ops", work.transcendental_ops);
    w.key("stages").begin_array();
    for (const StageWork &s : work.stages) {
        w.begin_object(Layout::Inline)
            .field("func", s.func_name)
            .field("stage", s.stage_index)
            .field("points", s.points)
            .field("float_ops", s.ops_per_point.float_ops)
            .field("int_ops", s.ops_per_point.int_ops)
            .field("narrow_ops", s.ops_per_point.narrow_ops)
            .field("transcendental_ops", s.ops_per_point.transcendental_ops)
            .end_object();
    }
    w.end_array();
    w.key("gathers").begin_array();
    for (const GatherWork &g : work.gathers) {
        w.begin_object(Layout::Inline)
            .field("producer", g.producer)
            .field("consumer", g.consumer)
            .field("points_at_root", g.points_at_root)
            .field("points_if_recomputed", g.points_if_recomputed)
            .end_object();
    }
    w.end_array();
    w.end_object();

    std::ofstream os(path, std::ios::out | std::ios::trunc);
    user_assert(os.good()) << "ProfileGuided: cannot write work report '" << path << "'\n";
    os << w.str() << "\n";
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
