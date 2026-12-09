#include "EquivalenceVerifier.h"

#include "Candidates.h"
#include "HardwareProfile.h"
#include "SandboxedRunner.h"
#include "TraceAnalyzer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

Target strip_instrumentation_features(const Target &target) {
    return target
        .without_feature(Target::Profile)
        .without_feature(Target::ProfileByTimer)
        .without_feature(Target::NoBoundsQuery)
        .without_feature(Target::TraceLoads)
        .without_feature(Target::TraceStores)
        .without_feature(Target::TraceRealizations)
        .without_feature(Target::TracePipeline)
        .without_feature(Target::TraceBoundsRequired);
}

struct EquivalenceJITContext : JITUserContext {
    std::mutex mu;
    bool had_error = false;
    std::string error_msg;

    static void on_error(JITUserContext *ctx, const char *msg) {
        auto *self = static_cast<EquivalenceJITContext *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        self->had_error = true;
        if (self->error_msg.empty() && msg != nullptr) {
            self->error_msg = msg;
        }
    }

    EquivalenceJITContext() {
        handlers.custom_error = &EquivalenceJITContext::on_error;
    }
};

double compute_max_reduction_extent(const FuncGraphInfo &dag) {
    double max_n_red = 1.0;
    for (const FuncNode &node : dag.nodes) {
        for (const StageAnalysis &stage : node.stages) {
            if (stage.rvars.empty()) {
                continue;
            }
            double stage_red = 1.0;
            for (const DimBound &rv : stage.rvars) {
                const double ext = rv.extent_est > 1 ? static_cast<double>(rv.extent_est) : 1.0;
                stage_red = std::min(1e12, stage_red * ext);
            }
            max_n_red = std::max(max_n_red, stage_red);
        }
    }
    return max_n_red;
}

bool should_use_proxy_verification_bounds(const FuncGraphInfo &dag, uint64_t threshold_bytes) {
    uint64_t total_est_out_bytes = 0;
    for (const FuncNode &fn : dag.nodes) {
        if (fn.is_output) {
            total_est_out_bytes += static_cast<uint64_t>(std::max<int64_t>(0, fn.estimated_root_bytes));
        }
    }
    return total_est_out_bytes > threshold_bytes;
}

void zero_host_buffer(Buffer<> &buf) {
    if (!buf.defined()) {
        return;
    }
    halide_buffer_t *raw = buf.raw_buffer();
    if (raw != nullptr && raw->host != nullptr && buf.size_in_bytes() > 0) {
        std::memset(raw->host, 0, buf.size_in_bytes());
        if (!buf.device_dirty()) {
            buf.set_host_dirty(true);
        }
    }
}

bool buffer_covers_bounds(const Buffer<> &outer, const Buffer<> &inner) {
    if (!outer.defined() || !inner.defined() || outer.dimensions() != inner.dimensions()) {
        return false;
    }
    for (int d = 0; d < outer.dimensions(); ++d) {
        if (outer.dim(d).min() > inner.dim(d).min() ||
            outer.dim(d).max() < inner.dim(d).max()) {
            return false;
        }
    }
    return true;
}

Buffer<> unify_input_buffers(Buffer<> primary, Buffer<> secondary) {
    if (!secondary.defined()) {
        return primary;
    }
    if (!primary.defined()) {
        return secondary;
    }
    if (buffer_covers_bounds(primary, secondary)) {
        return primary;
    }
    if (buffer_covers_bounds(secondary, primary)) {
        return secondary;
    }
    if (primary.dimensions() != secondary.dimensions() || primary.type() != secondary.type()) {
        return primary;
    }

    if (primary.device_dirty()) {
        primary.copy_to_host();
    }
    if (secondary.device_dirty()) {
        secondary.copy_to_host();
    }

    const int dims = primary.dimensions();
    std::vector<int> extents(static_cast<size_t>(dims), 1);
    std::vector<int> mins(static_cast<size_t>(dims), 0);
    for (int d = 0; d < dims; ++d) {
        const int lo = std::min(primary.dim(d).min(), secondary.dim(d).min());
        const int hi = std::max(primary.dim(d).max(), secondary.dim(d).max());
        mins[static_cast<size_t>(d)] = lo;
        extents[static_cast<size_t>(d)] = std::max(1, hi - lo + 1);
    }

    Buffer<> merged(primary.type(), extents);
    merged.set_min(mins);
    zero_host_buffer(merged);
    merged.copy_from(secondary);
    merged.copy_from(primary);
    merged.set_host_dirty(true);
    return merged;
}

void bind_unified_verification_inputs(Pipeline &cand_pipe,
                                      const std::map<std::string, Buffer<>> &ref_inputs) {
    std::vector<Function> out_funcs;
    for (const Func &f : cand_pipe.outputs()) {
        out_funcs.push_back(f.function());
    }
    std::vector<InferredArgument> inferred = infer_arguments(Stmt(), out_funcs);
    for (InferredArgument &ia : inferred) {
        if (!ia.arg.is_buffer() || !ia.param.defined()) {
            continue;
        }
        Buffer<> c_buf = ia.param.buffer();
        auto rit = ref_inputs.find(ia.arg.name);
        if (rit != ref_inputs.end()) {
            c_buf = unify_input_buffers(c_buf, rit->second);
        }
        if (!c_buf.defined()) {
            continue;
        }
        if (c_buf.device_dirty()) {
            c_buf.copy_to_host();
        }
        if (!c_buf.device_dirty() && c_buf.raw_buffer() != nullptr &&
            c_buf.raw_buffer()->host != nullptr) {
            c_buf.set_host_dirty(true);
        }
        ia.param.set_buffer(c_buf);
    }
}

bool realize_reference_outputs(const Pipeline &reference_pipeline,
                               Pipeline &ref_pipe,
                               const FuncGraphInfo &dag,
                               const Target &host_target,
                               std::vector<Buffer<>> &ref_outputs,
                               std::string &error_out) {
    EquivalenceJITContext ref_ctx;
    ref_pipe.realize(&ref_ctx, Realization(ref_outputs), host_target);
    if (ref_ctx.had_error) {
        Pipeline mutable_src = reference_pipeline;
        const auto &jit_externs = mutable_src.get_jit_externs();
        Pipeline unscheduled_ref = clone_unscheduled_pipeline(reference_pipeline);
        for (size_t fi = 0; fi < dag.nodes.size(); ++fi) {
            if (!dag.nodes[fi].is_output && !dag.nodes[fi].is_extern &&
                dag.nodes[fi].estimated_root_bytes <= (int64_t{64} << 20)) {
                unscheduled_ref.get_func(fi).compute_root();
            }
        }
        if (!jit_externs.empty()) {
            unscheduled_ref.set_jit_externs(jit_externs);
        }
        for (Buffer<> &rb : ref_outputs) {
            zero_host_buffer(rb);
        }
        EquivalenceJITContext fallback_ctx;
        unscheduled_ref.realize(&fallback_ctx, Realization(ref_outputs), host_target);
        if (fallback_ctx.had_error) {
            error_out = "reference realization failed: " + fallback_ctx.error_msg;
            return false;
        }
    }
    for (Buffer<> &rb : ref_outputs) {
        rb.copy_to_host();
    }
    return true;
}

bool realize_candidate_outputs(Pipeline &cand_pipe,
                               const Target &cand_target,
                               std::vector<Buffer<>> &cand_outputs,
                               std::string &error_out) {
    EquivalenceJITContext cand_ctx;
    cand_pipe.realize(&cand_ctx, Realization(cand_outputs), cand_target);
    if (cand_ctx.had_error) {
        error_out = "candidate realization failed: " + cand_ctx.error_msg;
        return false;
    }
    for (size_t i = 0; i < cand_outputs.size(); ++i) {
        const int copy_err = cand_outputs[i].copy_to_host();
        if (copy_err != 0) {
            error_out = "copy_to_host failed on output[" + std::to_string(i) +
                        "] with code " + std::to_string(copy_err);
            return false;
        }
        cand_outputs[i].device_sync();
    }
    return true;
}

std::string format_coords(const std::vector<int> &coords) {
    std::ostringstream oss;
    oss << "(";
    for (size_t i = 0; i < coords.size(); ++i) {
        if (i > 0) {
            oss << ", ";
        }
        oss << coords[i];
    }
    oss << ")";
    return oss.str();
}

void record_mismatch(EquivalenceResult &res, const std::string &detail) {
    res.equivalent = false;
    if (res.mismatch_detail.empty()) {
        res.mismatch_detail = detail;
    }
}

void compare_signed_int_element(size_t output_idx,
                                const halide_type_t &type,
                                const uint8_t *ref_ptr,
                                const uint8_t *cand_ptr,
                                const std::vector<int> &coords,
                                uint64_t int_ulp_tol,
                                EquivalenceResult &res) {
    int64_t ref_v = 0;
    int64_t cand_v = 0;
    switch (type.bits) {
    case 8: {
        int8_t r = 0, c = 0;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        ref_v = r;
        cand_v = c;
        break;
    }
    case 16: {
        int16_t r = 0, c = 0;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        ref_v = r;
        cand_v = c;
        break;
    }
    case 32: {
        int32_t r = 0, c = 0;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        ref_v = r;
        cand_v = c;
        break;
    }
    case 64:
        std::memcpy(&ref_v, ref_ptr, sizeof(ref_v));
        std::memcpy(&cand_v, cand_ptr, sizeof(cand_v));
        break;
    default:
        if (std::memcmp(ref_ptr, cand_ptr, type.bytes()) != 0) {
            res.max_abs_err = std::max(res.max_abs_err, 1.0);
            record_mismatch(res, "output[" + std::to_string(output_idx) +
                                     "] int byte mismatch at " + format_coords(coords));
        }
        return;
    }

    if (cand_v == ref_v) {
        return;
    }

    const uint64_t diff_u = cand_v > ref_v ?
                                (static_cast<uint64_t>(cand_v) - static_cast<uint64_t>(ref_v)) :
                                (static_cast<uint64_t>(ref_v) - static_cast<uint64_t>(cand_v));
    const double abs_err = static_cast<double>(diff_u);
    const double abs_ref = ref_v == std::numeric_limits<int64_t>::min() ?
                               static_cast<double>(static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL) :
                               static_cast<double>(std::abs(ref_v));
    res.max_abs_err = std::max(res.max_abs_err, abs_err);
    res.max_rel_err = std::max(res.max_rel_err, abs_ref > 0.0 ? abs_err / abs_ref : abs_err);
    if (diff_u <= int_ulp_tol) {
        return;
    }
    std::ostringstream oss;
    oss << "output[" << output_idx << "] int mismatch at " << format_coords(coords)
        << ": cand=" << cand_v << ", ref=" << ref_v;
    record_mismatch(res, oss.str());
}

void compare_unsigned_int_element(size_t output_idx,
                                  const halide_type_t &type,
                                  const uint8_t *ref_ptr,
                                  const uint8_t *cand_ptr,
                                  const std::vector<int> &coords,
                                  uint64_t int_ulp_tol,
                                  EquivalenceResult &res) {
    if (type.bits == 1) {
        uint8_t r = 0, c = 0;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        const bool rb = (r != 0);
        const bool cb = (c != 0);
        if (cb != rb) {
            res.max_abs_err = std::max(res.max_abs_err, 1.0);
            res.max_rel_err = std::max(res.max_rel_err, 1.0);
            std::ostringstream oss;
            oss << "output[" << output_idx << "] bool mismatch at " << format_coords(coords)
                << ": cand=" << cb << ", ref=" << rb;
            record_mismatch(res, oss.str());
        }
        return;
    }

    uint64_t ref_v = 0;
    uint64_t cand_v = 0;
    switch (type.bits) {
    case 8: {
        uint8_t r = 0, c = 0;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        ref_v = r;
        cand_v = c;
        break;
    }
    case 16: {
        uint16_t r = 0, c = 0;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        ref_v = r;
        cand_v = c;
        break;
    }
    case 32: {
        uint32_t r = 0, c = 0;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        ref_v = r;
        cand_v = c;
        break;
    }
    case 64:
        std::memcpy(&ref_v, ref_ptr, sizeof(ref_v));
        std::memcpy(&cand_v, cand_ptr, sizeof(cand_v));
        break;
    default:
        if (std::memcmp(ref_ptr, cand_ptr, type.bytes()) != 0) {
            res.max_abs_err = std::max(res.max_abs_err, 1.0);
            record_mismatch(res, "output[" + std::to_string(output_idx) +
                                     "] uint byte mismatch at " + format_coords(coords));
        }
        return;
    }

    if (cand_v == ref_v) {
        return;
    }

    const uint64_t diff_u = cand_v > ref_v ? (cand_v - ref_v) : (ref_v - cand_v);
    const double abs_err = static_cast<double>(diff_u);
    const double abs_ref = static_cast<double>(ref_v);
    res.max_abs_err = std::max(res.max_abs_err, abs_err);
    res.max_rel_err = std::max(res.max_rel_err, abs_ref > 0.0 ? abs_err / abs_ref : abs_err);
    if (diff_u <= int_ulp_tol) {
        return;
    }
    std::ostringstream oss;
    oss << "output[" << output_idx << "] uint mismatch at " << format_coords(coords)
        << ": cand=" << cand_v << ", ref=" << ref_v;
    record_mismatch(res, oss.str());
}

void check_fp_element(size_t output_idx,
                      const std::vector<int> &coords,
                      bool ref_nan,
                      bool cand_nan,
                      bool ref_inf,
                      bool cand_inf,
                      bool ref_neg,
                      bool cand_neg,
                      double ref_val,
                      double cand_val,
                      double atol,
                      double rtol,
                      EquivalenceResult &res) {
    if (ref_nan || cand_nan) {
        if (ref_nan != cand_nan) {
            std::ostringstream oss;
            oss << "output[" << output_idx << "] NaN parity mismatch at " << format_coords(coords)
                << ": cand_nan=" << cand_nan << ", ref_nan=" << ref_nan;
            record_mismatch(res, oss.str());
        }
        return;
    }

    if (ref_inf || cand_inf) {
        if (ref_inf != cand_inf || ref_neg != cand_neg) {
            std::ostringstream oss;
            oss << "output[" << output_idx << "] Inf parity/sign mismatch at " << format_coords(coords)
                << ": cand=" << (cand_inf ? (cand_neg ? "-inf" : "+inf") : "finite")
                << ", ref=" << (ref_inf ? (ref_neg ? "-inf" : "+inf") : "finite");
            record_mismatch(res, oss.str());
        }
        return;
    }

    const double abs_err = std::abs(cand_val - ref_val);
    const double abs_ref = std::abs(ref_val);
    const double rel_err = abs_ref > 0.0 ? (abs_err / abs_ref) : abs_err;
    res.max_abs_err = std::max(res.max_abs_err, abs_err);
    res.max_rel_err = std::max(res.max_rel_err, rel_err);

    const double tol = atol + rtol * abs_ref;
    if (!(abs_err <= tol)) {
        std::ostringstream oss;
        oss << "output[" << output_idx << "] float mismatch at " << format_coords(coords)
            << ": cand=" << cand_val << ", ref=" << ref_val
            << ", abs_err=" << abs_err << " > tol=" << tol;
        record_mismatch(res, oss.str());
    }
}

bool compare_float_element(size_t output_idx,
                           const halide_type_t &type,
                           const uint8_t *ref_ptr,
                           const uint8_t *cand_ptr,
                           const std::vector<int> &coords,
                           double red_scale,
                           EquivalenceResult &res) {
    if (type.code == halide_type_float && type.bits == 32) {
        float r = 0.0f, c = 0.0f;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        check_fp_element(output_idx, coords,
                         std::isnan(r), std::isnan(c),
                         std::isinf(r), std::isinf(c),
                         std::signbit(r), std::signbit(c),
                         static_cast<double>(r), static_cast<double>(c),
                         1e-5 * red_scale, 1e-4 * red_scale, res);
        return true;
    }

    if (type.code == halide_type_float && type.bits == 64) {
        double r = 0.0, c = 0.0;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        check_fp_element(output_idx, coords,
                         std::isnan(r), std::isnan(c),
                         std::isinf(r), std::isinf(c),
                         std::signbit(r), std::signbit(c),
                         r, c,
                         1e-10 * red_scale, 1e-9 * red_scale, res);
        return true;
    }

    if (type.code == halide_type_float && type.bits == 16) {
        Halide::float16_t r, c;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        check_fp_element(output_idx, coords,
                         r.is_nan(), c.is_nan(),
                         r.is_infinity(), c.is_infinity(),
                         r.is_negative(), c.is_negative(),
                         static_cast<double>(r), static_cast<double>(c),
                         2e-2 * red_scale, 2e-2 * red_scale, res);
        return true;
    }

    if (type.code == halide_type_bfloat && type.bits == 16) {
        Halide::bfloat16_t r, c;
        std::memcpy(&r, ref_ptr, sizeof(r));
        std::memcpy(&c, cand_ptr, sizeof(c));
        check_fp_element(output_idx, coords,
                         r.is_nan(), c.is_nan(),
                         r.is_infinity(), c.is_infinity(),
                         r.is_negative(), c.is_negative(),
                         static_cast<double>(r), static_cast<double>(c),
                         2e-2 * red_scale, 2e-2 * red_scale, res);
        return true;
    }

    return false;
}

void compare_single_element(size_t output_idx,
                            const halide_type_t &type,
                            const uint8_t *ref_ptr,
                            const uint8_t *cand_ptr,
                            const std::vector<int> &coords,
                            double red_scale,
                            uint64_t int_ulp_tol,
                            EquivalenceResult &res) {
    if (type.code == halide_type_int) {
        compare_signed_int_element(output_idx, type, ref_ptr, cand_ptr, coords, int_ulp_tol, res);
        return;
    }
    if (type.code == halide_type_uint) {
        compare_unsigned_int_element(output_idx, type, ref_ptr, cand_ptr, coords, int_ulp_tol, res);
        return;
    }
    if (compare_float_element(output_idx, type, ref_ptr, cand_ptr, coords, red_scale, res)) {
        return;
    }
    if (std::memcmp(ref_ptr, cand_ptr, type.bytes()) != 0) {
        res.max_abs_err = std::max(res.max_abs_err, 1.0);
        record_mismatch(res, "output[" + std::to_string(output_idx) +
                                 "] raw element mismatch at " + format_coords(coords));
    }
}

void walk_and_compare_dims(size_t output_idx,
                           int dim_idx,
                           const halide_buffer_t *ref_raw,
                           const halide_buffer_t *cand_raw,
                           ptrdiff_t ref_elem_off,
                           ptrdiff_t cand_elem_off,
                           std::vector<int> &coords,
                           double red_scale,
                           uint64_t int_ulp_tol,
                           EquivalenceResult &res) {
    if (dim_idx < 0) {
        const int elem_bytes = ref_raw->type.bytes();
        const uint8_t *ref_ptr = ref_raw->host + ref_elem_off * elem_bytes;
        const uint8_t *cand_ptr = cand_raw->host + cand_elem_off * elem_bytes;
        compare_single_element(output_idx, ref_raw->type, ref_ptr, cand_ptr, coords, red_scale, int_ulp_tol, res);
        return;
    }

    const int lo = ref_raw->dim[dim_idx].min;
    const int hi = lo + ref_raw->dim[dim_idx].extent - 1;
    const ptrdiff_t ref_stride = ref_raw->dim[dim_idx].stride;
    const ptrdiff_t cand_stride = cand_raw->dim[dim_idx].stride;

    for (int c = lo; c <= hi; ++c) {
        coords[dim_idx] = c;
        const ptrdiff_t delta = static_cast<ptrdiff_t>(c - lo);
        walk_and_compare_dims(output_idx,
                              dim_idx - 1,
                              ref_raw,
                              cand_raw,
                              ref_elem_off + delta * ref_stride,
                              cand_elem_off + delta * cand_stride,
                              coords,
                              red_scale,
                              int_ulp_tol,
                              res);
    }
}

void compare_output_buffers(size_t output_idx,
                            const Buffer<> &ref_buf,
                            const Buffer<> &cand_buf,
                            double red_scale,
                            uint64_t int_ulp_tol,
                            EquivalenceResult &res) {
    if (!ref_buf.defined() || !cand_buf.defined()) {
        record_mismatch(res, "output[" + std::to_string(output_idx) + "] buffer is undefined");
        return;
    }
    if (ref_buf.type() != cand_buf.type() || ref_buf.dimensions() != cand_buf.dimensions()) {
        record_mismatch(res, "output[" + std::to_string(output_idx) + "] type or dimensionality mismatch");
        return;
    }

    const halide_buffer_t *ref_raw = ref_buf.raw_buffer();
    const halide_buffer_t *cand_raw = cand_buf.raw_buffer();
    if (ref_raw == nullptr || cand_raw == nullptr || ref_raw->host == nullptr || cand_raw->host == nullptr) {
        record_mismatch(res, "output[" + std::to_string(output_idx) + "] missing host allocation");
        return;
    }

    const int dims = ref_raw->dimensions;
    for (int d = 0; d < dims; ++d) {
        if (ref_raw->dim[d].min != cand_raw->dim[d].min ||
            ref_raw->dim[d].extent != cand_raw->dim[d].extent) {
            record_mismatch(res, "output[" + std::to_string(output_idx) + "] shape mismatch on dim " + std::to_string(d));
            return;
        }
        if (ref_raw->dim[d].extent <= 0) {
            return;
        }
    }

    std::vector<int> coords(static_cast<size_t>(dims), 0);
    walk_and_compare_dims(output_idx, dims - 1, ref_raw, cand_raw, 0, 0, coords, red_scale, int_ulp_tol, res);
}

}  // namespace

bool has_unsafe_race_directive(const ScheduleTree &tree) {
    for (const FuncScheduleSpec &fs : tree.funcs) {
        for (const StageScheduleSpec &st : fs.stages) {
            if (st.allow_race_conditions) {
                return true;
            }
        }
    }
    return false;
}

EquivalenceResult verify_numerical_equivalence(const Pipeline &reference_pipeline,
                                               const ScheduleTree &candidate,
                                               const FuncGraphInfo &dag,
                                               const Target &target,
                                               const Options &options) {
    EquivalenceResult result;
    if (!reference_pipeline.defined() || dag.nodes.empty()) {
        // Nothing to compare.
        result.equivalent = true;
        return result;
    }

    if (!can_host_jit_execute(target)) {
        result.equivalent = true;
        result.mismatch_detail = "skipped (cross-target)";
        return result;
    }

    ScopedParameterBindings outer_param_guard(reference_pipeline);

    try {
        const Target host_target = strip_instrumentation_features(get_host_target());
        const HardwareProfile host_hw = HardwareProfile::probe_for_target(host_target);
        const Target cand_target = strip_instrumentation_features(target);

        Pipeline mutable_src = reference_pipeline;
        const auto &jit_externs = mutable_src.get_jit_externs();

        Pipeline ref_pipe = clone_unscheduled_pipeline(reference_pipeline);
        ScheduleTree ref_sched = generate_baseline_schedule(dag, host_target, host_hw, options.tuning);
        ref_sched.apply_to_pipeline(ref_pipe, host_target);

        Pipeline cand_pipe = clone_unscheduled_pipeline(reference_pipeline);
        candidate.apply_to_pipeline(cand_pipe, cand_target);

        if (!jit_externs.empty()) {
            ref_pipe.set_jit_externs(jit_externs);
            cand_pipe.set_jit_externs(jit_externs);
        }

        const bool use_proxy = should_use_proxy_verification_bounds(
            dag, options.tuning.search.equiv_proxy_threshold_bytes);

        PreparedPipelineIO ref_probe_io;
        {
            ScopedParameterBindings probe_guard(reference_pipeline);
            ref_probe_io = prepare_pipeline_io(ref_pipe, dag, host_target, options, /*use_proxy_scale=*/use_proxy);
        }

        PreparedPipelineIO cand_io = prepare_pipeline_io(
            cand_pipe, dag, cand_target, options, /*use_proxy_scale=*/use_proxy);
        bind_unified_verification_inputs(cand_pipe, ref_probe_io.input_buffers);

        std::vector<Buffer<>> cand_outputs = std::move(cand_io.output_buffers);
        std::vector<Buffer<>> ref_outputs;
        ref_outputs.reserve(cand_outputs.size());
        for (Buffer<> &cb : cand_outputs) {
            zero_host_buffer(cb);
            Buffer<> rb = Buffer<>::make_with_shape_of(cb);
            zero_host_buffer(rb);
            ref_outputs.push_back(std::move(rb));
        }

        if (!realize_reference_outputs(reference_pipeline, ref_pipe, dag, host_target,
                                       ref_outputs, result.mismatch_detail)) {
            result.equivalent = false;
            return result;
        }

        if (!realize_candidate_outputs(cand_pipe, cand_target, cand_outputs, result.mismatch_detail)) {
            result.equivalent = false;
            return result;
        }

        bool has_float_stage = false;
        for (const FuncNode &fn : dag.nodes) {
            for (const Halide::Type &t : fn.output_types) {
                if (t.is_float()) {
                    has_float_stage = true;
                    break;
                }
            }
            if (has_float_stage) {
                break;
            }
        }
        const uint64_t int_ulp_tol = has_float_stage ? 1ULL : 0ULL;
        const double red_scale = std::sqrt(std::max(1.0, compute_max_reduction_extent(dag)));
        result.equivalent = true;  // until record_mismatch() reports a difference
        for (size_t i = 0; i < ref_outputs.size(); ++i) {
            compare_output_buffers(i, ref_outputs[i], cand_outputs[i], red_scale, int_ulp_tol, result);
        }
    } catch (const Halide::Error &e) {
        result.equivalent = false;
        result.mismatch_detail = std::string("Halide error during verification: ") + e.what();
    } catch (const std::exception &e) {
        result.equivalent = false;
        result.mismatch_detail = std::string("Exception during verification: ") + e.what();
    } catch (...) {
        result.equivalent = false;
        result.mismatch_detail = "Unknown exception during verification";
    }

    return result;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
