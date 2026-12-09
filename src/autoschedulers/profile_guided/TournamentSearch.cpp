#include "TournamentSearch.h"

#include "ASLog.h"
#include "Candidates.h"
#include "GroupEval.h"
#include "GuardSynthesizer.h"
#include "IsoSearch.h"
#include "Legality.h"
#include "Pruner.h"
#include "RecomputeOrStore.h"
#include "SandboxedRunner.h"
#include "SurrogateModel.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {
namespace {

// -----------------------------------------------------------------------------
// Target Capability & Budget Helpers
// -----------------------------------------------------------------------------

// Returns true when `target` binaries can be JIT-compiled and executed on this host.
bool can_execute_target_locally(const Target &target) {
    return can_host_jit_execute(target);
}

// Returns `target` stripped of profiling, bounds-query suppression, and tracing flags.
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

// Computes a bounded per-candidate execution timeout (in seconds) from remaining budget
// while preserving `reserve_sec` for downstream phases when possible.
double compute_run_timeout(const BudgetTimer &timer, double reserve_sec) {
    const double rem = timer.remaining_sec();
    const double avail = (std::max)(1.0, rem - reserve_sec);
    return (std::min)((std::max)(1.0, rem), std::clamp(avail, 4.0, 20.0));
}

// Returns true if any stage in `tree` enables `allow_race_conditions`.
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

// -----------------------------------------------------------------------------
// Numerical Equivalence Helpers
// -----------------------------------------------------------------------------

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

// Computes the largest estimated reduction trip count across all stages in `dag`
// (capped at 1e12) to scale floating-point error tolerances by sqrt(N_red).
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
                stage_red = (std::min)(1e12, stage_red * ext);
            }
            max_n_red = (std::max)(max_n_red, stage_red);
        }
    }
    return max_n_red;
}

// Returns true only when total estimated output bytes exceed `threshold_bytes`; smaller outputs
// verify at full dimensions so wide ShiftInwards tiles never fail on tiny proxy extents.
bool should_use_proxy_verification_bounds(const FuncGraphInfo &dag, uint64_t threshold_bytes) {
    uint64_t total_est_out_bytes = 0;
    for (const FuncNode &fn : dag.nodes) {
        if (fn.is_output) {
            total_est_out_bytes += static_cast<uint64_t>((std::max)(int64_t{0}, fn.estimated_root_bytes));
        }
    }
    return total_est_out_bytes > threshold_bytes;
}

// Zero-fills `buf`'s host allocation and marks host dirty when not device-dirty.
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

// Returns true when `outer` covers `inner`'s min/max bounds across all dimensions.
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

// Returns a host-resident `Buffer<>` whose domain spans the union of `primary` and `secondary`
// so both reference and candidate schedules can safely read from the same input buffer.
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
        const int lo = (std::min)(primary.dim(d).min(), secondary.dim(d).min());
        const int hi = (std::max)(primary.dim(d).max(), secondary.dim(d).max());
        mins[static_cast<size_t>(d)] = lo;
        extents[static_cast<size_t>(d)] = (std::max)(1, hi - lo + 1);
    }

    Buffer<> merged(primary.type(), extents);
    merged.set_min(mins);
    zero_host_buffer(merged);
    merged.copy_from(secondary);
    merged.copy_from(primary);
    merged.set_host_dirty(true);
    return merged;
}

// Rebinds inferred buffer parameters on `cand_pipe` to unified domains covering both
// candidate and `ref_inputs` bounds; caller must hold a `ScopedParameterBindings` guard.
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

// Realizes `ref_pipe` into `ref_outputs` on `host_target` (falling back to a conservative
// compute_root clone of `reference_pipeline` on error) and copies outputs to host.
// Populates `error_out` and returns false if reference execution fails.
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

// Realizes `cand_pipe` into `cand_outputs` on `cand_target` and syncs device outputs back
// to host memory. Populates `error_out` and returns false on realization or copy failure.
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

// Compares a single signed integer element for bit-exact equality, updating error metrics
// and recording the first mismatch in `res`.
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
            res.max_abs_err = (std::max)(res.max_abs_err, 1.0);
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
    const double abs_ref = ref_v == (std::numeric_limits<int64_t>::min)() ?
                               static_cast<double>(static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) + 1ULL) :
                               static_cast<double>(std::abs(ref_v));
    res.max_abs_err = (std::max)(res.max_abs_err, abs_err);
    res.max_rel_err = (std::max)(res.max_rel_err, abs_ref > 0.0 ? abs_err / abs_ref : abs_err);
    if (diff_u <= int_ulp_tol) {
        return;
    }
    std::ostringstream oss;
    oss << "output[" << output_idx << "] int mismatch at " << format_coords(coords)
        << ": cand=" << cand_v << ", ref=" << ref_v;
    record_mismatch(res, oss.str());
}

// Compares a single unsigned integer or boolean (`bits == 1`) element for exact equality
// (or `<= int_ulp_tol` when quantized from floating-point intermediate stages),
// updating error metrics and recording the first mismatch in `res`.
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
            res.max_abs_err = (std::max)(res.max_abs_err, 1.0);
            res.max_rel_err = (std::max)(res.max_rel_err, 1.0);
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
            res.max_abs_err = (std::max)(res.max_abs_err, 1.0);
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
    res.max_abs_err = (std::max)(res.max_abs_err, abs_err);
    res.max_rel_err = (std::max)(res.max_rel_err, abs_ref > 0.0 ? abs_err / abs_ref : abs_err);
    if (diff_u <= int_ulp_tol) {
        return;
    }
    std::ostringstream oss;
    oss << "output[" << output_idx << "] uint mismatch at " << format_coords(coords)
        << ": cand=" << cand_v << ", ref=" << ref_v;
    record_mismatch(res, oss.str());
}

// Checks NaN parity, Inf/sign parity, and `atol + rtol * |ref|` tolerance for one float element,
// updating `res.max_abs_err`, `res.max_rel_err`, and `res.mismatch_detail`.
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
    res.max_abs_err = (std::max)(res.max_abs_err, abs_err);
    res.max_rel_err = (std::max)(res.max_rel_err, rel_err);

    const double tol = atol + rtol * abs_ref;
    if (!(abs_err <= tol)) {
        std::ostringstream oss;
        oss << "output[" << output_idx << "] float mismatch at " << format_coords(coords)
            << ": cand=" << cand_val << ", ref=" << ref_val
            << ", abs_err=" << abs_err << " > tol=" << tol;
        record_mismatch(res, oss.str());
    }
}

// Dispatches float16/bfloat16/float32/float64 element comparison with reduction-scaled tolerances;
// returns true if `type` is a supported floating-point format, false otherwise.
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

// Dispatches element comparison by Halide scalar type into `res`.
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
        res.max_abs_err = (std::max)(res.max_abs_err, 1.0);
        record_mismatch(res, "output[" + std::to_string(output_idx) +
                                 "] raw element mismatch at " + format_coords(coords));
    }
}

// Recursively traverses dimension `dim_idx` down to 0, honoring arbitrary per-dimension strides
// in both `ref_raw` and `cand_raw`, and compares every element into `res`.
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

// Validates buffer metadata/shapes for output `output_idx` and compares all elements into `res`.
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

// -----------------------------------------------------------------------------
// Schedule Mode Resolution, Seed Preparation & Subgraph Tournament (Phases 2-3)
// -----------------------------------------------------------------------------

struct SubgraphVariantStats {
    double best_composite_ns = std::numeric_limits<double>::infinity();
    int composite_evals = 0;

    bool has_standalone = false;
    double standalone_ns = std::numeric_limits<double>::infinity();

    std::map<std::string, FuncProfileMetrics> best_metrics;

    double effective_score_ns(double fallback_roofline_ns) const {
        if (has_standalone && std::isfinite(standalone_ns)) {
            return standalone_ns;
        }
        if (composite_evals > 0 && std::isfinite(best_composite_ns) && best_composite_ns > 0.0) {
            return best_composite_ns;
        }
        return fallback_roofline_ns;
    }
};

struct TimedCandidate {
    ScheduleTree tree;
    double wall_time_ns = std::numeric_limits<double>::infinity();
};

struct PreparedSeedState {
    std::optional<ScheduleTree> working_seed;
    ScheduleTree baseline;
    std::map<std::string, FuncProfileMetrics> seed_metrics;
    double seed_wall_ns = std::numeric_limits<double>::infinity();
};

struct FinalistSelectionResult {
    ScheduleTree best_tree;
    double best_wall_ns = std::numeric_limits<double>::infinity();
    double baseline_wall_ns = std::numeric_limits<double>::infinity();
    std::vector<TimedCandidate> timed_candidates;
    std::set<uint64_t> evaluated_hashes;
};

double estimate_subgraph_roofline_ns(const ScheduleTree &tree,
                                     const FuncGraphInfo &dag,
                                     const std::vector<int> &func_indices) {
    double sum = 0.0;
    for (int idx : func_indices) {
        if (idx >= 0 && idx < static_cast<int>(dag.nodes.size())) {
            const FuncScheduleSpec *spec = tree.find_func(dag.nodes[idx].name);
            if (spec != nullptr && spec->placement != PlacementKind::ComputeInline) {
                sum += spec->est_roofline_ns;
            }
        }
    }
    return sum;
}

double estimate_total_roofline_ns(const ScheduleTree &tree) {
    double sum = 0.0;
    for (const FuncScheduleSpec &spec : tree.funcs) {
        if (spec.placement != PlacementKind::ComputeInline) {
            sum += spec.est_roofline_ns;
        }
    }
    return sum;
}

// Returns `dag.subgraphs`, or a single synthetic whole-DAG subgraph when `dag.subgraphs` is empty.
std::vector<Subgraph> build_effective_subgraphs(const FuncGraphInfo &dag) {
    if (!dag.subgraphs.empty()) {
        return dag.subgraphs;
    }
    Subgraph sg;
    sg.id = 0;
    for (int i = 0; i < static_cast<int>(dag.nodes.size()); ++i) {
        sg.func_indices.push_back(i);
        if (dag.nodes[i].is_output || dag.nodes[i].is_structural_cut) {
            sg.root_cut_func_indices.push_back(i);
        }
    }
    return {sg};
}

ScheduleTree graft_or_single(const FuncGraphInfo &dag, const std::vector<ScheduleTree> &per_sg) {
    if (per_sg.empty()) {
        return ScheduleTree{};
    }
    if (dag.subgraphs.empty()) {
        return per_sg[0];
    }
    return graft_subgraph_schedules(dag, per_sg);
}

double sum_subgraph_profile_ns(const CandidateRunResult &res,
                               const FuncGraphInfo &dag,
                               const std::vector<int> &func_indices) {
    double total_ns = 0.0;
    for (int idx : func_indices) {
        if (idx < 0 || idx >= static_cast<int>(dag.nodes.size())) {
            continue;
        }
        auto it = res.func_metrics.find(dag.nodes[idx].name);
        if (it != res.func_metrics.end()) {
            total_ns += it->second.time_ns + it->second.device_copy_time_ns;
        }
    }
    return total_ns;
}

// Appends per-Func profiled timing observations from `res` into `surrogate`
// (restricted to `restrict_indices` when non-null).
void record_surrogate_observations(SurrogateModel &surrogate,
                                   const ScheduleTree &candidate,
                                   const FuncGraphInfo &dag,
                                   const CandidateRunResult &res,
                                   const HardwareProfile &hw,
                                   const std::vector<int> *restrict_indices = nullptr) {
    auto record_one = [&](const FuncNode &node) {
        const FuncScheduleSpec *spec = candidate.find_func(node.name);
        auto mit = res.func_metrics.find(node.name);
        if (spec != nullptr && mit != res.func_metrics.end() && mit->second.time_ns > 0.0) {
            const double y_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
            const auto coords = SurrogateModel::extract_numeric_coords(*spec);
            surrogate.add_observation(
                SurrogateModel::extract_features(*spec, node, &mit->second, hw),
                y_ns,
                node.name,
                &coords);
        }
    };

    if (restrict_indices != nullptr) {
        for (int idx : *restrict_indices) {
            if (idx >= 0 && idx < static_cast<int>(dag.nodes.size())) {
                record_one(dag.nodes[idx]);
            }
        }
        return;
    }

    for (const FuncNode &node : dag.nodes) {
        record_one(node);
    }
}

// Copies profiled metrics for `func_indices` from `run_metrics` into `dest`,
// optionally clearing `dest` first.
void capture_subgraph_func_metrics(const FuncGraphInfo &dag,
                                   const std::vector<int> &func_indices,
                                   const std::map<std::string, FuncProfileMetrics> &run_metrics,
                                   bool clear_existing,
                                   std::map<std::string, FuncProfileMetrics> &dest) {
    if (clear_existing) {
        dest.clear();
    }
    for (int fidx : func_indices) {
        if (fidx < 0 || fidx >= static_cast<int>(dag.nodes.size())) {
            continue;
        }
        const std::string &fname = dag.nodes[fidx].name;
        auto mit = run_metrics.find(fname);
        if (mit != run_metrics.end()) {
            dest[fname] = mit->second;
        }
    }
}

// Resolves `ScheduleMode::Auto` into `Full`, `Partial`, or `Refine` based on how many
// non-trivial stages and outputs were already scheduled in `lifted_schedule`.
ScheduleMode resolve_effective_schedule_mode(const Options &options,
                                             const FuncGraphInfo &dag,
                                             const ScheduleTree *lifted_schedule,
                                             int num_lifted_touched,
                                             int num_nontrivial_funcs) {
    if (options.schedule_mode != ScheduleMode::Auto) {
        return options.schedule_mode;
    }
    if (lifted_schedule == nullptr || num_lifted_touched <= 0) {
        return ScheduleMode::Full;
    }

    for (const FuncNode &fn : dag.nodes) {
        if (!fn.is_output) {
            continue;
        }
        const FuncScheduleSpec *ls = lifted_schedule->find_func(fn.name);
        if (!ls || !ls->has_lock(ScheduleLock::Stages)) {
            return ScheduleMode::Partial;
        }
    }

    if (num_nontrivial_funcs <= 0 || num_lifted_touched >= num_nontrivial_funcs) {
        return ScheduleMode::Refine;
    }
    return ScheduleMode::Partial;
}

// Freezes cold stages (`< refine_freeze_share` of total profiled time) with `ScheduleLock::All`
// on `working_seed` while unlocking hot bottleneck stages and their same-subgraph producers;
// returns the count of unlocked stages.
size_t freeze_cold_stages_for_refinement(ScheduleTree &working_seed,
                                         const FuncGraphInfo &dag,
                                         const std::map<std::string, FuncProfileMetrics> &seed_metrics,
                                         const SearchTuningConfig &stune) {
    struct StageCost {
        int idx = 0;
        double ns = 0.0;
    };
    double total_prof_ns = 0.0;
    std::vector<StageCost> costs;
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        const FuncNode &fn = dag.nodes[i];
        if (fn.is_extern) {
            continue;
        }
        double c_ns = 0.0;
        auto mit = seed_metrics.find(fn.name);
        if (mit != seed_metrics.end()) {
            c_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
        }
        total_prof_ns += c_ns;
        costs.push_back(StageCost{static_cast<int>(i), c_ns});
    }
    std::stable_sort(costs.begin(), costs.end(),
                     [](const StageCost &a, const StageCost &b) { return a.ns > b.ns; });

    std::set<int> hot_unlocked;
    const size_t top_b = (std::min)(static_cast<size_t>((std::max)(1, stune.nnls_top_bottlenecks)), costs.size());
    for (size_t bi = 0; bi < top_b; ++bi) {
        if (total_prof_ns > 0.0 &&
            costs[bi].ns < stune.refine_freeze_share * total_prof_ns &&
            bi > 0) {
            continue;
        }
        hot_unlocked.insert(costs[bi].idx);
        // Unlock immediate same-subgraph producers so fusion lattice moves remain open.
        for (const std::string &pname : dag.nodes[costs[bi].idx].producers) {
            const FuncNode *pn = dag.find_node(pname);
            if (pn != nullptr && pn->subgraph_id == dag.nodes[costs[bi].idx].subgraph_id && !pn->is_extern) {
                hot_unlocked.insert(pn->topo_index);
            }
        }
    }

    for (size_t i = 0; i < working_seed.funcs.size(); ++i) {
        if (dag.nodes[i].is_extern || !hot_unlocked.count(static_cast<int>(i))) {
            working_seed.funcs[i].lock_mask = ScheduleLock::All;
        } else {
            working_seed.funcs[i].lock_mask = ScheduleLock::None;
        }
    }
    return hot_unlocked.size();
}

// Prepares the lifted seed schedule and baseline `ScheduleTree` for `eff_mode`.
// In `Refine` mode, profiles and times the lifted seed (updating `surrogate` and `total_evals`)
// and freezes cold stages so Phase 2-4 focus solely on hot bottlenecks.
PreparedSeedState prepare_lifted_seed_and_freeze_cold_stages(const Pipeline &pipeline,
                                                             const FuncGraphInfo &dag,
                                                             const TraceReport &trace,
                                                             const Target &target,
                                                             const HardwareProfile &hw,
                                                             const Options &options,
                                                             ScheduleMode eff_mode,
                                                             const ScheduleTree *lifted_schedule,
                                                             int num_lifted_touched,
                                                             BudgetTimer &timer,
                                                             SurrogateModel &surrogate,
                                                             int &total_evals) {
    PreparedSeedState state;
    const bool has_matching_seed = (lifted_schedule != nullptr &&
                                    eff_mode != ScheduleMode::Full &&
                                    lifted_schedule->funcs.size() == dag.nodes.size());

    if (has_matching_seed) {
        state.working_seed = *lifted_schedule;

        if (eff_mode == ScheduleMode::Retarget) {
            // Preserve placement skeleton while unlocking stage splits/vectors/unrolls for new silicon.
            for (FuncScheduleSpec &fs : state.working_seed->funcs) {
                bool has_custom_race = false;
                for (const StageScheduleSpec &st : fs.stages) {
                    if (st.allow_race_conditions) {
                        has_custom_race = true;
                    }
                }
                if (!has_custom_race && fs.lock_mask != ScheduleLock::None) {
                    fs.lock_mask = ScheduleLock::Placement;
                    fs.stages.clear();
                }
            }
            aslog(1) << "ProfileGuided: mode=retarget (preserving placement skeleton across "
                     << num_lifted_touched << " funcs).\n";
        } else if (eff_mode == ScheduleMode::Refine) {
            apply_hardware_binding_and_legality(
                *state.working_seed, dag, trace.trace_succeeded ? &trace : nullptr,
                target, hw, options.tuning.grammar);

            if (can_execute_target_locally(target) || !options.exec_hook.empty()) {
                const double seed_timeout = (std::min)(15.0, (std::max)(3.0, timer.remaining_sec() * 0.25));
                CandidateRunResult prof_res = evaluate_candidate(
                    pipeline, *state.working_seed, dag, target, hw, options,
                    /*collect_profile_counters=*/true, seed_timeout);
                ++total_evals;
                if (prof_res.succeeded) {
                    record_surrogate_observations(surrogate, *state.working_seed, dag, prof_res, hw);
                    state.seed_metrics = prof_res.func_metrics;
                }
                CandidateRunResult wall_res = evaluate_candidate(
                    pipeline, *state.working_seed, dag, target, hw, options,
                    /*collect_profile_counters=*/false, seed_timeout);
                ++total_evals;
                if (wall_res.succeeded && wall_res.wall_time_ns > 0.0) {
                    state.seed_wall_ns = wall_res.wall_time_ns;
                } else if (prof_res.succeeded && prof_res.wall_time_ns > 0.0) {
                    state.seed_wall_ns = prof_res.wall_time_ns;
                }
            }

            const size_t num_unlocked = freeze_cold_stages_for_refinement(
                *state.working_seed, dag, state.seed_metrics, options.tuning.search);
            aslog(1) << "ProfileGuided: mode=refine (seed wall_time="
                     << (std::isfinite(state.seed_wall_ns) ? (state.seed_wall_ns * 1e-6) : -1.0)
                     << " ms, unlocked " << num_unlocked << "/" << dag.nodes.size() << " hot stages).\n";
        } else if (eff_mode == ScheduleMode::Partial) {
            aslog(1) << "ProfileGuided: mode=partial (anchoring " << num_lifted_touched
                     << " user-scheduled stages).\n";
        }
    }

    const ScheduleTree *seed_ptr = state.working_seed.has_value() ? &(*state.working_seed) : nullptr;
    state.baseline = (eff_mode == ScheduleMode::Refine && lifted_schedule != nullptr &&
                      lifted_schedule->funcs.size() == dag.nodes.size()) ?
                         *lifted_schedule :
                         generate_baseline_schedule(dag, target, hw, options.tuning, seed_ptr);
    if (eff_mode == ScheduleMode::Refine) {
        apply_hardware_binding_and_legality(
            state.baseline, dag, trace.trace_succeeded ? &trace : nullptr,
            target, hw, options.tuning.grammar);
    }
    return state;
}

// Phase 2: Enumerates and analytically prunes/ranks candidate ScheduleTrees per subgraph,
// falling back to `baseline` whenever a subgraph pool would otherwise be empty.
std::vector<std::vector<ScheduleTree>> build_subgraph_candidate_pools(
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
    const ScheduleTree &baseline,
    int num_subgraphs,
    const ScheduleTree *locked_seed = nullptr,
    DecisionLog *dlog = nullptr) {
    std::vector<std::vector<ScheduleTree>> pools(static_cast<size_t>(num_subgraphs));
    const int raw_limit = (std::max)(options.num_candidates * 4, 64);
    if (dlog != nullptr) {
        dlog->subgraphs.assign(static_cast<size_t>(num_subgraphs), SubgraphSearchEntry{});
    }

    for (int s = 0; s < num_subgraphs; ++s) {
        const uint64_t sg_seed = options.seed ^ (static_cast<uint64_t>(s + 1) * 0x9e3779b97f4a7c15ULL);
        const int sg_nodes = (s < static_cast<int>(dag.subgraphs.size())) ?
                                 static_cast<int>(dag.subgraphs[static_cast<size_t>(s)].func_indices.size()) :
                                 8;
        const int sg_raw_limit =
            (num_subgraphs >= 8 && sg_nodes <= 4) ? (std::min)(raw_limit, 24) : raw_limit;
        std::vector<ScheduleTree> raw = enumerate_subgraph_candidates(
            dag, trace, s, target, hw, sg_raw_limit, sg_seed, options.tuning, locked_seed, &baseline);
        const size_t raw_count = raw.size();

        SubgraphPruneStats pstats;
        std::vector<ScheduleTree> ranked = filter_and_rank_candidates(
            std::move(raw), dag, trace, s, target, hw,
            options.num_candidates, options.memory_limit_bytes, options.tuning, &pstats);
        if (ranked.empty()) {
            ranked.push_back(baseline);
        }

        if (dlog != nullptr) {
            SubgraphSearchEntry &se = dlog->subgraphs[static_cast<size_t>(s)];
            se.subgraph_id = s;
            if (s < static_cast<int>(dag.subgraphs.size())) {
                for (int fi : dag.subgraphs[static_cast<size_t>(s)].func_indices) {
                    if (fi >= 0 && fi < static_cast<int>(dag.nodes.size())) {
                        se.func_names.push_back(dag.nodes[fi].name);
                    }
                }
            }
            se.enumerated_count = static_cast<int>(raw_count);
            se.unique_count = pstats.unique_count;
            se.feasible_count = pstats.feasible_count;
            se.selected_count = static_cast<int>(ranked.size());
            se.soft_fallback_used = pstats.soft_fallback_used;
            se.reject_histogram = std::move(pstats.reject_histogram);
            se.selected_archetypes = std::move(pstats.selected_archetypes);
        }

        aslog(1) << "ProfileGuided [Phase 2]: subgraph " << s << "/" << num_subgraphs
                 << " pruned " << raw_count << " -> " << ranked.size() << " candidates.\n";
        pools[static_cast<size_t>(s)] = std::move(ranked);
    }

    return pools;
}

void record_batch_eval_summary(DecisionLog *dlog,
                               const std::string &stage,
                               int requested,
                               double budget_sec,
                               double elapsed_sec,
                               const std::vector<CandidateRunResult> &results) {
    if (dlog == nullptr) {
        return;
    }
    BatchEvalEntry be;
    be.stage = stage;
    be.requested = requested;
    be.budget_sec = budget_sec;
    be.elapsed_sec = elapsed_sec;
    std::vector<double> compile_secs;
    for (const CandidateRunResult &r : results) {
        if (r.compile_sec > 0.0) {
            compile_secs.push_back(r.compile_sec);
        }
        if (r.succeeded) {
            ++be.succeeded;
            if (r.wall_time_ns > 0.0 && std::isfinite(r.wall_time_ns)) {
                const double w_ms = r.wall_time_ns * 1e-6;
                if (be.best_wall_ms < 0.0 || w_ms < be.best_wall_ms) {
                    be.best_wall_ms = w_ms;
                }
            }
        } else if (r.timed_out) {
            ++be.timed_out;
            if (be.first_error.empty() && !r.error_message.empty()) {
                be.first_error = r.error_message;
            }
        } else {
            ++be.failed;
            if (be.first_error.empty() && !r.error_message.empty()) {
                be.first_error = r.error_message;
            }
        }
    }
    if (!compile_secs.empty()) {
        std::nth_element(compile_secs.begin(), compile_secs.begin() + compile_secs.size() / 2, compile_secs.end());
        be.median_compile_sec = compile_secs[compile_secs.size() / 2];
    }
    dlog->batches.push_back(std::move(be));
}

// Largest median compile time observed for the full (non-isolated) pipeline, or 0 when unknown.
double full_pipeline_compile_sec(const DecisionLog &dlog) {
    double sec = 0.0;
    for (const BatchEvalEntry &b : dlog.batches) {
        if (b.stage.rfind("phase3b_isolated", 0) != 0) {
            sec = (std::max)(sec, b.median_compile_sec);
        }
    }
    return sec;
}

// Ranks variant indices in `pool` by standalone latency (if measured), then composite
// tournament latency, then analytical Roofline lower bound.
std::vector<int> rank_subgraph_variants(const std::vector<ScheduleTree> &pool,
                                        const std::vector<SubgraphVariantStats> &stats,
                                        const FuncGraphInfo &dag,
                                        const std::vector<int> &func_indices) {
    bool any_standalone = false;
    bool any_composite = false;
    for (const SubgraphVariantStats &st : stats) {
        if (st.has_standalone && std::isfinite(st.standalone_ns)) {
            any_standalone = true;
        }
        if (st.composite_evals > 0 && std::isfinite(st.best_composite_ns) && st.best_composite_ns > 0.0) {
            any_composite = true;
        }
    }

    std::vector<int> order(pool.size());
    for (size_t i = 0; i < pool.size(); ++i) {
        order[i] = static_cast<int>(i);
    }

    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        const SubgraphVariantStats &sa = stats[static_cast<size_t>(a)];
        const SubgraphVariantStats &sb = stats[static_cast<size_t>(b)];

        if (any_standalone) {
            if (sa.has_standalone != sb.has_standalone) {
                return sa.has_standalone;
            }
            if (sa.has_standalone && sb.has_standalone && sa.standalone_ns != sb.standalone_ns) {
                return sa.standalone_ns < sb.standalone_ns;
            }
        }

        if (any_composite) {
            const bool a_meas = sa.composite_evals > 0 && std::isfinite(sa.best_composite_ns) && sa.best_composite_ns > 0.0;
            const bool b_meas = sb.composite_evals > 0 && std::isfinite(sb.best_composite_ns) && sb.best_composite_ns > 0.0;
            if (a_meas != b_meas) {
                return a_meas;
            }
            if (a_meas && b_meas && sa.best_composite_ns != sb.best_composite_ns) {
                return sa.best_composite_ns < sb.best_composite_ns;
            }
        }

        const double ra = estimate_subgraph_roofline_ns(pool[static_cast<size_t>(a)], dag, func_indices);
        const double rb = estimate_subgraph_roofline_ns(pool[static_cast<size_t>(b)], dag, func_indices);
        if (ra != rb) {
            return ra < rb;
        }
        return a < b;
    });

    return order;
}

// Phase 3a: Evaluates round-robin grafted composite schedules with profiling enabled,
// updating `surrogate`, per-variant `all_stats`, `subgraph_sum_ns`, `phase3_timed`,
// `successful_composite_runs`, and `total_evals`.
void run_subgraph_tournament(const Pipeline &pipeline,
                             const FuncGraphInfo &dag,
                             const std::vector<Subgraph> &subgraphs,
                             const std::vector<std::vector<ScheduleTree>> &pools,
                             const Target &target,
                             const HardwareProfile &hw,
                             const Options &options,
                             BudgetTimer &timer,
                             double phase3_reserve_sec,
                             SurrogateModel &surrogate,
                             std::vector<std::vector<SubgraphVariantStats>> &all_stats,
                             std::vector<double> &subgraph_sum_ns,
                             std::vector<TimedCandidate> &phase3_timed,
                             int &successful_composite_runs,
                             int &total_evals,
                             DecisionLog *dlog = nullptr) {
    const int num_subgraphs = static_cast<int>(subgraphs.size());
    const SearchTuningConfig &stune = options.tuning.search;
    const bool prefer_isolated_subgraphs =
        (stune.enable_isolated_subgraph_eval && num_subgraphs > 1 &&
         static_cast<int>(dag.nodes.size()) >= stune.isolated_subgraph_min_func_graph_nodes);
    int max_rounds = 0;
    for (const auto &pool : pools) {
        max_rounds = (std::max)(max_rounds, static_cast<int>(pool.size()));
    }
    if (prefer_isolated_subgraphs) {
        // On deep multi-subgraph DAGs (>=48 nodes, >=6 subgraphs), go straight to Phase 3b
        // isolated micro-evaluation (~10x faster per candidate) so Phase 3c & Phase 4 have
        // full budget for whole-DAG grafted finalists and CloneSoftCut rewrites.
        const int iso_rounds =
            (static_cast<int>(dag.nodes.size()) >= 48 && num_subgraphs >= 6) ?
                0 :
                ((static_cast<int>(dag.nodes.size()) >= 48) ?
                     2 :
                     (std::max)(2, effective_compile_workers(options, hw, target)));
        max_rounds = (std::min)(max_rounds, iso_rounds);
    } else if (target.has_gpu_feature() && num_subgraphs >= 2) {
        // On multi-subgraph GPU pipelines, Phase 3a has no per-subgraph profile attribution;
        // cap Phase 3a at 8 composite rounds so Phase 3b can isolate reduction/scatter subgraphs
        // and Phase 3c can graft the independent winners.
        max_rounds = (std::min)(max_rounds, 8);
    }

    aslog(1) << "ProfileGuided [Phase 3]: starting simultaneous tournament ("
             << max_rounds << " max rounds across " << num_subgraphs << " subgraphs).\n";

    if (max_rounds <= 0 || timer.expired(phase3_reserve_sec)) {
        return;
    }

    std::vector<ScheduleTree> batch_trees;
    std::vector<std::vector<int>> batch_chosen_idx;
    batch_trees.reserve(static_cast<size_t>(max_rounds));
    batch_chosen_idx.reserve(static_cast<size_t>(max_rounds));

    for (int k = 0; k < max_rounds; ++k) {
        std::vector<ScheduleTree> chosen(static_cast<size_t>(num_subgraphs));
        std::vector<int> chosen_idx(static_cast<size_t>(num_subgraphs), 0);
        for (int s = 0; s < num_subgraphs; ++s) {
            const int v = k % static_cast<int>(pools[static_cast<size_t>(s)].size());
            chosen[static_cast<size_t>(s)] = pools[static_cast<size_t>(s)][static_cast<size_t>(v)];
            chosen_idx[static_cast<size_t>(s)] = v;
        }
        batch_trees.push_back(graft_or_single(dag, chosen));
        batch_chosen_idx.push_back(std::move(chosen_idx));
    }

    const double full_avail = (std::max)(1.5, timer.remaining_sec() - phase3_reserve_sec);
    const double batch_budget = prefer_isolated_subgraphs ?
                                    (std::min)(full_avail, (std::max)(9.5, full_avail * 0.55)) :
                                    full_avail;
    // Disable host-thread sampling profiler (`Target::Profile`) on GPU targets, deep (`>= 22`-node)
    // CPU chains, single-subgraph pipelines (`subgraphs.size() == 1`), and batches containing
    // `.sme_streaming()` closures (which `LowerSMEStreamingTasks` outlines outside profiler scopes).
    bool batch_uses_sme_streaming = false;
    for (const ScheduleTree &bt : batch_trees) {
        for (const FuncScheduleSpec &fs : bt.funcs) {
            for (const StageScheduleSpec &st : fs.stages) {
                if (!st.sme_streaming_var.empty()) {
                    batch_uses_sme_streaming = true;
                    break;
                }
            }
            if (batch_uses_sme_streaming) {
                break;
            }
        }
        if (batch_uses_sme_streaming) {
            break;
        }
    }
    const bool use_composite_prof =
        !target.has_gpu_feature() && !batch_uses_sme_streaming &&
        (dag.nodes.size() < 22) && (subgraphs.size() > 1);
    const double t_b0 = timer.elapsed_sec();
    std::vector<CandidateRunResult> batch_results = evaluate_candidates_batch(
        pipeline, batch_trees, dag, target, hw, options,
        /*collect_profile_counters=*/use_composite_prof, batch_budget);
    record_batch_eval_summary(
        dlog, "phase3a_composite", max_rounds, batch_budget, timer.elapsed_sec() - t_b0, batch_results);

    for (int k = 0; k < max_rounds; ++k) {
        const CandidateRunResult &res = batch_results[static_cast<size_t>(k)];
        const ScheduleTree &composite = batch_trees[static_cast<size_t>(k)];
        const auto &chosen_idx = batch_chosen_idx[static_cast<size_t>(k)];
        if (res.timed_out && res.error_message == "Batch budget expired") {
            continue;
        }
        ++total_evals;

        if (!res.succeeded) {
            aslog(2) << "ProfileGuided [Phase 3]: round " << k << " failed ("
                     << res.error_message << ").\n";
            continue;
        }

        ++successful_composite_runs;
        // Only carry Phase 3a wall-clock times directly into Phase 3c finalist comparison when
        // Phase 3a ran un-instrumented (`!use_composite_prof`, i.e. `Halide::Tools::benchmark`).
        if (!use_composite_prof && res.wall_time_ns > 0.0 && std::isfinite(res.wall_time_ns)) {
            phase3_timed.push_back(TimedCandidate{composite, res.wall_time_ns});
        }
        record_surrogate_observations(surrogate, composite, dag, res, hw);

        for (int s = 0; s < num_subgraphs; ++s) {
            const Subgraph &sg = subgraphs[static_cast<size_t>(s)];
            const int v = chosen_idx[static_cast<size_t>(s)];
            double sg_ns = (num_subgraphs == 1 && res.wall_time_ns > 0.0) ?
                               res.wall_time_ns :
                               sum_subgraph_profile_ns(res, dag, sg.func_indices);
            if (sg_ns <= 0.0 && res.wall_time_ns > 0.0) {
                sg_ns = res.wall_time_ns / static_cast<double>((std::max)(1, num_subgraphs));
            }

            subgraph_sum_ns[static_cast<size_t>(s)] += sg_ns;
            SubgraphVariantStats &vs = all_stats[static_cast<size_t>(s)][static_cast<size_t>(v)];
            vs.composite_evals += 1;

            if (sg_ns > 0.0 && sg_ns < vs.best_composite_ns) {
                vs.best_composite_ns = sg_ns;
                capture_subgraph_func_metrics(dag, sg.func_indices, res.func_metrics,
                                              /*clear_existing=*/true, vs.best_metrics);
            } else if (vs.best_metrics.empty()) {
                capture_subgraph_func_metrics(dag, sg.func_indices, res.func_metrics,
                                              /*clear_existing=*/false, vs.best_metrics);
            }
        }

        aslog(2) << "ProfileGuided [Phase 3]: round " << k
                 << " wall=" << (res.wall_time_ns * 1e-6) << " ms, samples=" << res.total_samples << "\n";
    }
}

// Phase 3b: Runs isolated standalone profiling on self-contained subgraphs whose sampling
// profiler signal was starved by much heavier subgraphs during composite tournament rounds.
void run_skew_standalone_fallback(const Pipeline &pipeline,
                                  const FuncGraphInfo &dag,
                                  const std::vector<Subgraph> &subgraphs,
                                  const std::vector<std::vector<ScheduleTree>> &pools,
                                  const Target &target,
                                  const HardwareProfile &hw,
                                  const Options &options,
                                  BudgetTimer &timer,
                                  double phase3_reserve_sec,
                                  SurrogateModel &surrogate,
                                  std::vector<std::vector<SubgraphVariantStats>> &all_stats,
                                  const std::vector<double> &subgraph_sum_ns,
                                  int successful_composite_runs,
                                  int &total_evals,
                                  DecisionLog *dlog = nullptr) {
    const SearchTuningConfig &stune = options.tuning.search;
    const int num_subgraphs = static_cast<int>(subgraphs.size());
    const bool large_multi_sg =
        (stune.enable_isolated_subgraph_eval &&
         static_cast<int>(dag.nodes.size()) >= stune.isolated_subgraph_min_func_graph_nodes);
    const double graft_reserve =
        large_multi_sg ?
            (successful_composite_runs <= 0 ?
                 (std::min)(10.0, (std::max)(8.0, phase3_reserve_sec * 0.45)) :
                 (std::max)(10.0, phase3_reserve_sec * 0.78)) :
            (std::min)(6.5, (std::max)(4.5, phase3_reserve_sec * 0.55));
    if (num_subgraphs <= 1 || num_subgraphs > stune.skew_max_subgraphs || dag.subgraphs.empty() ||
        (successful_composite_runs <= 0 && !large_multi_sg) || timer.expired(graft_reserve + 1.5)) {
        return;
    }

    std::vector<double> mean_sg_ns(static_cast<size_t>(num_subgraphs), 0.0);
    double total_mean_ns = 0.0;
    double max_mean_ns = 0.0;
    if (successful_composite_runs > 0) {
        for (int s = 0; s < num_subgraphs; ++s) {
            mean_sg_ns[static_cast<size_t>(s)] =
                subgraph_sum_ns[static_cast<size_t>(s)] / static_cast<double>(successful_composite_runs);
            total_mean_ns += mean_sg_ns[static_cast<size_t>(s)];
            max_mean_ns = (std::max)(max_mean_ns, mean_sg_ns[static_cast<size_t>(s)]);
        }
    }

    // Prioritize heaviest / full-resolution subgraphs first so isolated evaluation never starves
    // downstream output stages on deep multi-octave pyramids (`interpolate`, `lens_blur`, `local_laplacian`).
    std::vector<int> sg_eval_order(static_cast<size_t>(num_subgraphs));
    for (int s = 0; s < num_subgraphs; ++s) {
        sg_eval_order[static_cast<size_t>(s)] = s;
    }
    auto sg_points_of = [&](int s) -> int64_t {
        int64_t pts = 0;
        for (int fidx : subgraphs[static_cast<size_t>(s)].func_indices) {
            if (fidx >= 0 && fidx < static_cast<int>(dag.nodes.size())) {
                pts += (std::max)(int64_t{0}, dag.nodes[fidx].estimated_root_points);
            }
        }
        return pts;
    };
    auto sg_has_reduction_or_scatter = [&](int s) -> bool {
        for (int fidx : subgraphs[static_cast<size_t>(s)].func_indices) {
            if (fidx >= 0 && fidx < static_cast<int>(dag.nodes.size())) {
                for (const StageAnalysis &sa : dag.nodes[fidx].stages) {
                    if (sa.has_scatter_store || !sa.rvars.empty()) {
                        return true;
                    }
                }
            }
        }
        return false;
    };
    std::stable_sort(sg_eval_order.begin(), sg_eval_order.end(), [&](int a, int b) {
        const double ta = mean_sg_ns[static_cast<size_t>(a)];
        const double tb = mean_sg_ns[static_cast<size_t>(b)];
        if (std::abs(ta - tb) > 1e-3) {
            return ta > tb;
        }
        // When composite profiling had no per-subgraph attribution (e.g. GPU targets), evaluate
        // reduction/scatter subgraphs before pure pointwise subgraphs so Phase 3b optimizes
        // bottlenecks first.
        const bool ra = sg_has_reduction_or_scatter(a);
        const bool rb = sg_has_reduction_or_scatter(b);
        if (ra != rb) {
            return ra;
        }
        return sg_points_of(a) > sg_points_of(b);
    });

    // Module 4 (`IsoSearch` Subgraph Isomorphism Deduplication & ASHA Multi-Fidelity Screening):
    // Partition subgraphs into extent-normalized structural isomorphism classes per cache regime so
    // repeated stencil/pyramid stages only compile and profile their canonical representative once.
    const std::vector<SubgraphIsoGroup> iso_groups =
        build_subgraph_isomorphism_groups(dag, subgraphs, hw);
    std::map<int, const SubgraphIsoGroup *> rep_to_iso_group;
    std::set<int> non_rep_isomorphic_subgraphs;
    for (const SubgraphIsoGroup &grp : iso_groups) {
        rep_to_iso_group[grp.representative_sg] = &grp;
        for (int member : grp.member_subgraphs) {
            if (member != grp.representative_sg) {
                non_rep_isomorphic_subgraphs.insert(member);
            }
        }
    }

    // Pre-filter runnable heavy subgraphs so we can slice remaining Phase 3b time fairly
    // across them instead of letting the first large subgraph (`sg 0`) starve downstream hotspots.
    const int max_isolated_subgraphs = large_multi_sg ? 5 : num_subgraphs;
    std::vector<int> runnable_sgs;
    for (int s : sg_eval_order) {
        if (non_rep_isomorphic_subgraphs.count(s) > 0) {
            continue;
        }
        const Subgraph &sg = subgraphs[static_cast<size_t>(s)];
        if ((!stune.enable_isolated_subgraph_eval && !sg.external_producer_indices.empty()) ||
            pools[static_cast<size_t>(s)].size() <= 1) {
            continue;
        }
        int64_t sg_total_points = 0;
        for (int fidx : sg.func_indices) {
            if (fidx >= 0 && fidx < static_cast<int>(dag.nodes.size())) {
                sg_total_points += (std::max)(int64_t{0}, dag.nodes[fidx].estimated_root_points);
            }
        }
        if (sg_total_points <= 8192 && mean_sg_ns[static_cast<size_t>(s)] < 50000.0) {
            continue;
        }
        const bool below_share = (total_mean_ns > 0.0 &&
                                  mean_sg_ns[static_cast<size_t>(s)] < stune.skew_share_threshold * total_mean_ns);
        const bool high_ratio = (max_mean_ns > 0.0 &&
                                 mean_sg_ns[static_cast<size_t>(s)] * stune.skew_ratio_threshold < max_mean_ns);
        const bool unmeasured = (total_mean_ns <= 0.0);
        const bool unattributed_multi_sg =
            ((target.has_gpu_feature() || static_cast<int>(dag.nodes.size()) >= 22) &&
             num_subgraphs >= 2 && pools[static_cast<size_t>(s)].size() >= 6);
        const bool heavy_unexhausted =
            ((large_multi_sg &&
              static_cast<int>(pools[static_cast<size_t>(s)].size()) > successful_composite_runs &&
              (unmeasured || mean_sg_ns[static_cast<size_t>(s)] >= 0.05 * total_mean_ns)) ||
             unattributed_multi_sg);
        if (below_share || high_ratio || unmeasured || heavy_unexhausted) {
            runnable_sgs.push_back(s);
            if (static_cast<int>(runnable_sgs.size()) >= max_isolated_subgraphs) {
                break;
            }
        }
    }

    int isolated_batches_run = 0;
    for (size_t r_idx = 0; r_idx < runnable_sgs.size(); ++r_idx) {
        const int s = runnable_sgs[r_idx];
        if (timer.expired(graft_reserve + 1.0)) {
            break;
        }
        const Subgraph &sg = subgraphs[static_cast<size_t>(s)];

        std::vector<int> current_order = rank_subgraph_variants(
            pools[static_cast<size_t>(s)], all_stats[static_cast<size_t>(s)], dag, sg.func_indices);
        const double rem_iso_sec = timer.remaining_sec() - graft_reserve;
        // Stop before launching another multi-candidate compile batch on large multi-subgraph
        // pipelines once less than 5s of isolation budget remain, protecting Phase 3c grafting.
        if (rem_iso_sec < (r_idx > 0 && large_multi_sg ? 5.0 : 2.2)) {
            break;
        }
        int total_rem_nodes = 0;
        for (size_t k = r_idx; k < runnable_sgs.size(); ++k) {
            total_rem_nodes += (std::max)(1, static_cast<int>(subgraphs[static_cast<size_t>(runnable_sgs[k])].func_indices.size()));
        }
        const int my_nodes = (std::max)(1, static_cast<int>(sg.func_indices.size()));
        const int remaining_sgs = static_cast<int>(runnable_sgs.size() - r_idx);
        const double sg_slice_sec =
            (remaining_sgs > 1) ?
                (std::max)(2.2, rem_iso_sec * (static_cast<double>(my_nodes) / static_cast<double>((std::max)(1, total_rem_nodes)))) :
                rem_iso_sec;
        const ASHABudgetPlan asha = plan_asha_rungs(
            static_cast<int>(current_order.size()),
            (std::max)(stune.skew_top_candidates, 6),
            options.profile_runs,
            options.warmup_runs,
            sg_slice_sec);
        int top_n = (std::min)(asha.rung1_candidates, static_cast<int>(current_order.size()));
        if (large_multi_sg && r_idx == 0) {
            // Keep the first giant-subgraph isolated batch to a lean single wave (`<= 3` CPU /
            // `<= 4` GPU) so worker LLVM compiles do not contend and finish well inside `sg_slice_sec`.
            const int lean_cap = target.has_gpu_feature() ? 4 : 3;
            top_n = (std::min)({top_n, lean_cap, (std::max)(2, effective_compile_workers(options, hw, target))});
        } else if (target.has_gpu_feature() && sg_slice_sec < 4.5) {
            top_n = (std::min)(top_n, 4);
        }

        aslog(1) << "ProfileGuided [Phase 3]: subgraph " << s
                 << " ASHA Rung 1 isolated micro-evaluation on top " << top_n << " candidates.\n";

        std::vector<ScheduleTree> sg_batch;
        std::vector<int> sg_batch_v;
        sg_batch.reserve(static_cast<size_t>(top_n));
        sg_batch_v.reserve(static_cast<size_t>(top_n));
        for (int i = 0; i < top_n; ++i) {
            const int v = current_order[static_cast<size_t>(i)];
            sg_batch.push_back(pools[static_cast<size_t>(s)][static_cast<size_t>(v)]);
            sg_batch_v.push_back(v);
        }
        // Ensure at least one `SelfWrapRoot` privatized scatter candidate (if present in the pool)
        // is evaluated in Phase 3b even if composite rankings penalized it via another subgraph.
        auto has_self_wrap = [](const ScheduleTree &t) {
            for (const FuncScheduleSpec &fs : t.funcs) {
                for (const VirtualStageSpec &vn : fs.virtual_nodes) {
                    if (vn.kind == VirtualNodeKind::SelfWrapRoot) {
                        return true;
                    }
                }
            }
            return false;
        };
        if (!sg_batch.empty() &&
            std::none_of(sg_batch.begin(), sg_batch.end(), has_self_wrap)) {
            for (size_t i = static_cast<size_t>(top_n); i < current_order.size(); ++i) {
                const int v = current_order[i];
                if (has_self_wrap(pools[static_cast<size_t>(s)][static_cast<size_t>(v)])) {
                    sg_batch.back() = pools[static_cast<size_t>(s)][static_cast<size_t>(v)];
                    sg_batch_v.back() = v;
                    break;
                }
            }
        }

        Options rung1_opts = options;
        rung1_opts.profile_runs = asha.rung1_profile_runs;
        rung1_opts.warmup_runs = asha.rung1_warmup_runs;

        const bool use_iso_prof = !target.has_gpu_feature() && (sg.func_indices.size() < 20);
        const double sg_budget = (std::max)(1.5, sg_slice_sec * asha.rung1_budget_fraction);
        const double t_iso0 = timer.elapsed_sec();
        std::vector<CandidateRunResult> sg_results = evaluate_candidates_batch(
            pipeline, sg_batch, dag, target, hw, rung1_opts,
            /*collect_profile_counters=*/use_iso_prof, sg_budget,
            /*isolated_subgraph_id=*/s, /*enforce_batch_hard_cap=*/true);
        record_batch_eval_summary(
            dlog, "phase3b_isolated_sg_" + std::to_string(s),
            top_n, sg_budget, timer.elapsed_sec() - t_iso0, sg_results);
        ++isolated_batches_run;

        for (size_t i = 0; i < sg_results.size(); ++i) {
            const CandidateRunResult &res = sg_results[i];
            if (res.timed_out && res.error_message == "Batch budget expired") {
                continue;
            }
            ++total_evals;
            if (!res.succeeded) {
                continue;
            }
            const int v = sg_batch_v[i];
            const ScheduleTree &cand = sg_batch[i];
            record_surrogate_observations(surrogate, cand, dag, res, hw, &sg.func_indices);
            const double prof_ns = sum_subgraph_profile_ns(res, dag, sg.func_indices);
            const double score_ns = res.wall_time_ns > 0.0 ? res.wall_time_ns : prof_ns;

            SubgraphVariantStats &vs = all_stats[static_cast<size_t>(s)][static_cast<size_t>(v)];
            if (score_ns > 0.0 && (!vs.has_standalone || score_ns < vs.standalone_ns)) {
                vs.has_standalone = true;
                vs.standalone_ns = score_ns;
                capture_subgraph_func_metrics(dag, sg.func_indices, res.func_metrics,
                                              /*clear_existing=*/false, vs.best_metrics);
            }
        }

        // Transfer canonical representative's winning schedule traits to all isomorphic peer subgraphs!
        auto git = rep_to_iso_group.find(s);
        if (git != rep_to_iso_group.end() && git->second->member_subgraphs.size() > 1) {
            std::vector<int> rep_ranked = rank_subgraph_variants(
                pools[static_cast<size_t>(s)], all_stats[static_cast<size_t>(s)], dag, sg.func_indices);
            const int best_rep_v = rep_ranked[0];
            const SubgraphVariantStats &rep_vs = all_stats[static_cast<size_t>(s)][best_rep_v];
            if (rep_vs.has_standalone) {
                for (int peer : git->second->member_subgraphs) {
                    if (peer == s || pools[static_cast<size_t>(peer)].empty()) {
                        continue;
                    }
                    const int peer_v = transfer_isomorphic_winner_variant(
                        dag, sg, pools[static_cast<size_t>(s)][best_rep_v],
                        subgraphs[static_cast<size_t>(peer)], pools[static_cast<size_t>(peer)]);
                    SubgraphVariantStats &p_vs = all_stats[static_cast<size_t>(peer)][peer_v];
                    if (!p_vs.has_standalone) {
                        p_vs.has_standalone = true;
                        p_vs.standalone_ns = rep_vs.standalone_ns;
                    }
                }
            }
        }
    }
}

// Ranks variants for every subgraph and merges the top-1 variant's profiled metrics
// on top of `seed_metrics` into `best_profile_metrics_out`.
std::vector<std::vector<int>> select_best_subgraph_variants(
    const FuncGraphInfo &dag,
    const std::vector<Subgraph> &subgraphs,
    const std::vector<std::vector<ScheduleTree>> &subgraph_pools,
    const std::vector<std::vector<SubgraphVariantStats>> &all_stats,
    const std::map<std::string, FuncProfileMetrics> &seed_metrics,
    std::map<std::string, FuncProfileMetrics> &best_profile_metrics_out,
    DecisionLog *dlog = nullptr) {
    const int num_subgraphs = static_cast<int>(subgraphs.size());
    std::vector<std::vector<int>> ranked_orders(static_cast<size_t>(num_subgraphs));
    best_profile_metrics_out = seed_metrics;

    for (int s = 0; s < num_subgraphs; ++s) {
        ranked_orders[static_cast<size_t>(s)] = rank_subgraph_variants(
            subgraph_pools[static_cast<size_t>(s)],
            all_stats[static_cast<size_t>(s)],
            dag,
            subgraphs[static_cast<size_t>(s)].func_indices);
        const int best_v = ranked_orders[static_cast<size_t>(s)][0];
        const SubgraphVariantStats &vs = all_stats[static_cast<size_t>(s)][static_cast<size_t>(best_v)];
        for (const auto &kv : vs.best_metrics) {
            best_profile_metrics_out[kv.first] = kv.second;
        }
        if (dlog != nullptr && s < static_cast<int>(dlog->subgraphs.size())) {
            SubgraphSearchEntry &se = dlog->subgraphs[static_cast<size_t>(s)];
            se.winning_variant_idx = best_v;
            if (best_v >= 0 && best_v < static_cast<int>(se.selected_archetypes.size())) {
                se.winning_archetype = se.selected_archetypes[static_cast<size_t>(best_v)];
            }
            const double rf_ns = estimate_subgraph_roofline_ns(
                subgraph_pools[static_cast<size_t>(s)][static_cast<size_t>(best_v)],
                dag, subgraphs[static_cast<size_t>(s)].func_indices);
            se.winning_score_ms = vs.effective_score_ns(rf_ns) * 1e-6;
            se.score_source = vs.has_standalone ?
                                  "standalone" :
                                  (std::isfinite(vs.best_composite_ns) ? "composite" : "roofline");
        }
    }

    return ranked_orders;
}

// Builds deduplicated composite finalist schedules from per-subgraph top-1/top-2 variants
// (all-top-1, single-subgraph top-2 swaps for up to the 3 heaviest subgraphs, and all-top-2).
std::vector<ScheduleTree> build_grafted_composites(
    const FuncGraphInfo &dag,
    const std::vector<Subgraph> &subgraphs,
    const std::vector<std::vector<ScheduleTree>> &pools,
    const std::vector<std::vector<int>> &ranked_orders,
    const std::vector<std::vector<SubgraphVariantStats>> &all_stats) {
    const int num_subgraphs = static_cast<int>(subgraphs.size());
    std::vector<ScheduleTree> top1_per_sg(static_cast<size_t>(num_subgraphs));
    std::vector<ScheduleTree> top2_per_sg(static_cast<size_t>(num_subgraphs));

    for (int s = 0; s < num_subgraphs; ++s) {
        const auto &order = ranked_orders[static_cast<size_t>(s)];
        const auto &pool = pools[static_cast<size_t>(s)];
        const int idx1 = order[0];
        const int idx2 = order.size() > 1 ? order[1] : order[0];
        top1_per_sg[static_cast<size_t>(s)] = pool[static_cast<size_t>(idx1)];
        top2_per_sg[static_cast<size_t>(s)] = pool[static_cast<size_t>(idx2)];
    }

    std::vector<ScheduleTree> composites;
    std::set<uint64_t> seen_hashes;
    auto push_unique = [&](ScheduleTree tree) {
        const uint64_t h = tree.structural_hash();
        if (seen_hashes.insert(h).second) {
            composites.push_back(std::move(tree));
        }
    };

    push_unique(graft_or_single(dag, top1_per_sg));

    std::vector<int> sg_by_weight(static_cast<size_t>(num_subgraphs));
    for (int s = 0; s < num_subgraphs; ++s) {
        sg_by_weight[static_cast<size_t>(s)] = s;
    }
    std::stable_sort(sg_by_weight.begin(), sg_by_weight.end(), [&](int a, int b) {
        const int va = ranked_orders[static_cast<size_t>(a)][0];
        const int vb = ranked_orders[static_cast<size_t>(b)][0];
        const double ra = estimate_subgraph_roofline_ns(
            pools[static_cast<size_t>(a)][static_cast<size_t>(va)], dag, subgraphs[static_cast<size_t>(a)].func_indices);
        const double rb = estimate_subgraph_roofline_ns(
            pools[static_cast<size_t>(b)][static_cast<size_t>(vb)], dag, subgraphs[static_cast<size_t>(b)].func_indices);
        const double wa = all_stats[static_cast<size_t>(a)][static_cast<size_t>(va)].effective_score_ns(ra);
        const double wb = all_stats[static_cast<size_t>(b)][static_cast<size_t>(vb)].effective_score_ns(rb);
        return wa > wb;
    });

    int swaps_added = 0;
    for (int s : sg_by_weight) {
        if (swaps_added >= 3) {
            break;
        }
        if (ranked_orders[static_cast<size_t>(s)].size() > 1) {
            std::vector<ScheduleTree> alt = top1_per_sg;
            alt[static_cast<size_t>(s)] = top2_per_sg[static_cast<size_t>(s)];
            push_unique(graft_or_single(dag, alt));
            ++swaps_added;
        }
    }

    push_unique(graft_or_single(dag, top2_per_sg));
    return composites;
}

// Phase 3c: Grafts top-1/top-2 subgraph winners and benchmarks them (plus `baseline`) without
// profiler instrumentation to measure un-perturbed wall-clock latency, falling back to
// `phase3_timed` if budget expires before finalist runs complete.
FinalistSelectionResult evaluate_grafted_finalists(
    const Pipeline &pipeline,
    const FuncGraphInfo &dag,
    const std::vector<Subgraph> &subgraphs,
    const std::vector<std::vector<ScheduleTree>> &subgraph_pools,
    const std::vector<std::vector<int>> &ranked_orders,
    const std::vector<std::vector<SubgraphVariantStats>> &all_stats,
    const ScheduleTree &baseline,
    ScheduleMode eff_mode,
    double seed_wall_ns,
    const std::vector<TimedCandidate> &phase3_timed,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
    BudgetTimer &timer,
    int &total_evals,
    std::map<std::string, FuncProfileMetrics> &best_profile_metrics,
    SurrogateModel &surrogate,
    DecisionLog *dlog = nullptr) {
    FinalistSelectionResult out;
    std::vector<ScheduleTree> grafted_candidates =
        build_grafted_composites(dag, subgraphs, subgraph_pools, ranked_orders, all_stats);

    const bool has_refined_seed_time = (eff_mode == ScheduleMode::Refine && std::isfinite(seed_wall_ns));
    out.best_tree = has_refined_seed_time ?
                        baseline :
                        (!grafted_candidates.empty() ? grafted_candidates[0] : baseline);
    out.best_wall_ns = has_refined_seed_time ?
                           seed_wall_ns :
                           std::numeric_limits<double>::infinity();
    out.baseline_wall_ns = seed_wall_ns;

    if (has_refined_seed_time) {
        out.timed_candidates.push_back(TimedCandidate{baseline, seed_wall_ns});
        out.evaluated_hashes.insert(baseline.structural_hash());
    }

    // Reuse exact full-pipeline timings already collected during Phase 3a (`phase3_timed`) so
    // single-subgraph pipelines and already-benchmarked composites never re-compile in Phase 3c.
    const uint64_t base_hash_seed = baseline.structural_hash();
    for (const TimedCandidate &tc : phase3_timed) {
        if (!std::isfinite(tc.wall_time_ns) || tc.wall_time_ns <= 0.0) {
            continue;
        }
        const uint64_t h = tc.tree.structural_hash();
        if (out.evaluated_hashes.insert(h).second) {
            out.timed_candidates.push_back(tc);
        }
        if (h == base_hash_seed && !std::isfinite(out.baseline_wall_ns)) {
            out.baseline_wall_ns = tc.wall_time_ns;
        }
        if (tc.wall_time_ns < out.best_wall_ns) {
            out.best_wall_ns = tc.wall_time_ns;
            out.best_tree = tc.tree;
        }
    }

    const bool large_dag = (dag.nodes.size() >= 36 && subgraphs.size() >= 6);
    const bool no_composite_yet = phase3_timed.empty() && !has_refined_seed_time;
    const size_t max_finalists = (large_dag || no_composite_yet) ? size_t{1} : size_t{8};
    std::vector<ScheduleTree> finalists_batch;
    for (const ScheduleTree &grafted : grafted_candidates) {
        if (finalists_batch.size() >= max_finalists) {
            break;
        }
        if (out.evaluated_hashes.insert(grafted.structural_hash()).second) {
            finalists_batch.push_back(grafted);
        }
    }
    if (!large_dag && !no_composite_yet &&
        out.evaluated_hashes.insert(baseline.structural_hash()).second) {
        finalists_batch.push_back(baseline);
    }

    if (!finalists_batch.empty() && !timer.expired(0.5)) {
        const bool need_whole_func_graph_profile =
            best_profile_metrics.empty() && !target.has_gpu_feature() && (dag.nodes.size() < 22);
        const double graft_frac = (large_dag || no_composite_yet) ? 0.95 : 0.85;
        const double graft_budget = (std::max)(2.0, (timer.remaining_sec() - 0.3) * graft_frac);
        const double t_gf0 = timer.elapsed_sec();
        std::vector<CandidateRunResult> graft_results = evaluate_candidates_batch(
            pipeline, finalists_batch, dag, target, hw, options,
            /*collect_profile_counters=*/need_whole_func_graph_profile, graft_budget);
        record_batch_eval_summary(
            dlog, "phase3c_finalists", static_cast<int>(finalists_batch.size()),
            graft_budget, timer.elapsed_sec() - t_gf0, graft_results);
        const uint64_t base_hash = baseline.structural_hash();
        for (size_t idx = 0; idx < graft_results.size(); ++idx) {
            const CandidateRunResult &res = graft_results[idx];
            if (res.timed_out && res.error_message == "Batch budget expired") {
                continue;
            }
            ++total_evals;
            if (!res.succeeded || res.wall_time_ns <= 0.0) {
                continue;
            }
            const uint64_t h = finalists_batch[idx].structural_hash();
            if (h == base_hash) {
                out.baseline_wall_ns = res.wall_time_ns;
            }
            out.timed_candidates.push_back(TimedCandidate{finalists_batch[idx], res.wall_time_ns});
            aslog(1) << "ProfileGuided [Phase 3]: finalist wall_time="
                     << (res.wall_time_ns * 1e-6) << " ms.\n";
            if (need_whole_func_graph_profile && !res.func_metrics.empty()) {
                record_surrogate_observations(surrogate, finalists_batch[idx], dag, res, hw);
            }
            if (res.wall_time_ns < out.best_wall_ns) {
                out.best_wall_ns = res.wall_time_ns;
                out.best_tree = finalists_batch[idx];
                if (need_whole_func_graph_profile && !res.func_metrics.empty()) {
                    best_profile_metrics = res.func_metrics;
                }
            }
        }
    }

    if (!std::isfinite(out.best_wall_ns) && !phase3_timed.empty()) {
        const uint64_t grafted_hash = out.best_tree.structural_hash();
        for (const TimedCandidate &tc : phase3_timed) {
            out.timed_candidates.push_back(tc);
            if (tc.tree.structural_hash() == grafted_hash && tc.wall_time_ns < out.best_wall_ns) {
                out.best_wall_ns = tc.wall_time_ns;
            }
        }
        if (!std::isfinite(out.best_wall_ns)) {
            for (const TimedCandidate &tc : phase3_timed) {
                if (tc.wall_time_ns < out.best_wall_ns) {
                    out.best_wall_ns = tc.wall_time_ns;
                    out.best_tree = tc.tree;
                }
            }
        }
    }

    return out;
}

// -----------------------------------------------------------------------------
// Phase 4: Counter-Guided Neighborhood, CEGAR Repairs & Coordinate Descent
// -----------------------------------------------------------------------------

struct ProposedNeighbor {
    ScheduleTree tree;
    int subgraph_id = 0;
    std::set<std::string> mutated_funcs;
    double predicted_ns = 0.0;
    std::string operator_name = "Neighbor";
};

void clear_compute_with_links(ScheduleTree &tree, const std::string &func_name) {
    for (FuncScheduleSpec &fs : tree.funcs) {
        if (fs.func_name == func_name || fs.compute_with_func == func_name) {
            fs.compute_with_func.clear();
            fs.compute_with_var.clear();
        }
    }
}

bool is_var_referenced_externally(const ScheduleTree &tree,
                                  const std::string &func_name,
                                  const std::string &var_name) {
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if ((fs.compute_at_func == func_name && fs.compute_at_var == var_name) ||
            (fs.store_at_func == func_name && fs.store_at_var == var_name) ||
            (fs.compute_with_func == func_name && fs.compute_with_var == var_name)) {
            return true;
        }
    }
    return false;
}

bool has_upstream_attached_producers(const ScheduleTree &tree, const std::string &func_name) {
    for (const FuncScheduleSpec &fs : tree.funcs) {
        if (fs.func_name != func_name &&
            (fs.compute_at_func == func_name || fs.store_at_func == func_name)) {
            return true;
        }
    }
    return false;
}

LoopAnnotation get_loop_annotation(const StageScheduleSpec &st, const std::string &var) {
    for (const LoopBinding &lb : st.bindings) {
        if (lb.var == var) {
            return lb.annotation;
        }
    }
    return LoopAnnotation::Serial;
}

void set_loop_annotation(StageScheduleSpec &st,
                         const std::string &var,
                         LoopAnnotation ann,
                         bool is_rvar = false) {
    for (LoopBinding &lb : st.bindings) {
        if (lb.var == var) {
            lb.annotation = ann;
            return;
        }
    }
    st.bindings.push_back(LoopBinding{var, ann, is_rvar});
}

bool is_fused_source_var(const StageScheduleSpec &st, const std::string &var) {
    for (const FuseDirective &fd : st.fuses) {
        if (fd.var1 == var || fd.var2 == var) {
            return true;
        }
    }
    return false;
}

int min_downstream_split_factor(const StageScheduleSpec &st, const std::string &split_inner_var) {
    int min_f = 1;
    for (const SplitDirective &sp : st.splits) {
        if (sp.old_var == split_inner_var) {
            min_f = (std::max)(min_f, sp.factor);
        }
    }
    return min_f;
}

// Classifies whether `loop_var` in `stage_index` of `node` derives from an `RVar`,
// and whether it carries a sequential / non-associative self-dependency.
void classify_stage_loop_rvar(const FuncNode &node,
                              int stage_index,
                              const std::string &loop_var,
                              bool &is_rvar_out,
                              bool &is_sequential_rvar_out) {
    is_rvar_out = false;
    is_sequential_rvar_out = false;
    if (stage_index < 0 || stage_index >= static_cast<int>(node.stages.size())) {
        return;
    }

    const StageAnalysis &sa = node.stages[stage_index];
    for (size_t ri = 0; ri < sa.rvars.size(); ++ri) {
        const std::string &rname = sa.rvars[ri].var;
        if (loop_var == rname ||
            loop_var.rfind(rname + ".", 0) == 0 ||
            loop_var.rfind(rname + "_", 0) == 0) {
            is_rvar_out = true;
            if (sa.has_sequential_self_dep ||
                (ri < sa.rvar_is_associative.size() && !sa.rvar_is_associative[ri])) {
                is_sequential_rvar_out = true;
            }
        }
    }
}

// Estimates operational arithmetic intensity (ALU + load ops per observed memory byte) for `node`.
double estimate_func_alu_per_byte(const FuncNode &node, const FuncProfileMetrics &metrics) {
    int64_t ops_per_pt = 1;
    for (const StageAnalysis &sa : node.stages) {
        ops_per_pt += sa.ops.total_alu_ops() + sa.ops.loads;
    }
    const double total_alu_est = static_cast<double>((std::max)(uint64_t{1}, metrics.points_computed)) *
                                 static_cast<double>(ops_per_pt);
    const double total_bytes_obs = static_cast<double>(
        (std::max)(uint64_t{1}, metrics.bytes_loaded + metrics.bytes_stored));
    return total_alu_est / total_bytes_obs;
}

// Proposes storage-order toggles (planar <-> interleaved) and innermost pure loop swaps
// when `metrics` reports non-zero gather or scatter instructions on `node`.
void propose_gather_scatter_neighbors(const ScheduleTree &base_tree,
                                      const FuncNode &node,
                                      const FuncProfileMetrics &metrics,
                                      const HardwareProfile &hw,
                                      std::vector<ProposedNeighbor> &out) {
    if (metrics.gathers + metrics.scatters == 0) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    if (node.stages.empty() || node.stages[0].pure_dims.size() < 2) {
        return;
    }

    // Toggle interleaved vs planar storage_order on internal non-cut buffers.
    if (!node.is_output && !node.is_extern && !node.is_structural_cut && node.root_bounds.size() >= 2) {
        ScheduleTree cand = base_tree;
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            const std::string &d0 = node.root_bounds[0].var;
            const bool currently_planar = fs->storage_order.empty() || fs->storage_order[0] == d0;
            fs->storage_order.clear();
            if (currently_planar) {
                if (node.root_bounds.size() >= 3) {
                    fs->storage_order.push_back(node.root_bounds[2].var);
                    fs->storage_order.push_back(node.root_bounds[0].var);
                    fs->storage_order.push_back(node.root_bounds[1].var);
                    for (size_t d = 3; d < node.root_bounds.size(); ++d) {
                        fs->storage_order.push_back(node.root_bounds[d].var);
                    }
                } else {
                    fs->storage_order.push_back(node.root_bounds[1].var);
                    fs->storage_order.push_back(node.root_bounds[0].var);
                }
                fs->align_dim_var = fs->storage_order[0];
            } else {
                fs->align_dim_var.clear();
                fs->align_modulus = 0;
            }
            out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
        }
    }

    // Swap the two innermost pure stage reorder dimensions (transferring Vectorize only onto a bounded split).
    const StageScheduleSpec &st0 = orig->stages[0];
    if (st0.stage_index != 0 || st0.reorder_vars.size() < 2) {
        return;
    }
    const std::string &v0 = st0.reorder_vars[0];
    const std::string &v1 = st0.reorder_vars[1];
    const LoopAnnotation a0 = get_loop_annotation(st0, v0);
    const LoopAnnotation a1 = get_loop_annotation(st0, v1);

    const bool safe_to_swap =
        a0 != LoopAnnotation::Parallel && a1 != LoopAnnotation::Parallel &&
        a0 != LoopAnnotation::GPUBlock && a1 != LoopAnnotation::GPUBlock &&
        !is_var_referenced_externally(base_tree, node.name, v0) &&
        !is_var_referenced_externally(base_tree, node.name, v1);
    if (!safe_to_swap) {
        return;
    }

    ScheduleTree cand = base_tree;
    FuncScheduleSpec *fs = cand.find_func(node.name);
    if (fs == nullptr) {
        return;
    }
    clear_compute_with_links(cand, node.name);
    std::swap(fs->stages[0].reorder_vars[0], fs->stages[0].reorder_vars[1]);

    // Never leave an unbounded outer loop inside `Vectorize`: only swap when `v1` is a pure split inner var.
    if (a0 == LoopAnnotation::Vectorize && a1 == LoopAnnotation::Serial) {
        for (SplitDirective &sp : fs->stages[0].splits) {
            if (sp.inner_var == v1 && !sp.is_rvar) {
                const int lanes = !node.output_types.empty() ?
                                      hw.simd.natural_lanes(node.output_types[0]) :
                                      4;
                sp.factor = (std::max)(sp.factor, lanes);
                set_loop_annotation(fs->stages[0], v0, LoopAnnotation::Serial);
                set_loop_annotation(fs->stages[0], v1, LoopAnnotation::Vectorize);
                out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
                break;
            }
        }
    } else if (a0 != LoopAnnotation::Vectorize) {
        out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
    }
}

// CEGAR Symptom A (Low Thread Utilization): Proposes outer parallel loop fusion,
// `GuardWithIf -> ShiftInwards` tail conversion, and cache-line stride alignment when a
// CPU `ComputeRoot` stage exhibits low active-thread utilization or task starvation.
void propose_cegar_utilization_repairs(const ScheduleTree &base_tree,
                                       const FuncNode &node,
                                       const FuncProfileMetrics &metrics,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       const SearchTuningConfig &stune,
                                       std::vector<ProposedNeighbor> &out) {
    if (node.is_extern || target.has_gpu_feature()) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement != PlacementKind::ComputeRoot || orig->stages.empty()) {
        return;
    }

    const int eff_threads = (std::max)(1, hw.core_topology.effective_threads());
    if (eff_threads <= 1) {
        return;
    }

    const double eta = metrics.avg_active_threads > 0.0 ?
                           (metrics.avg_active_threads / static_cast<double>(eff_threads)) :
                           1.0;
    const bool underutilized = (eta < stune.cegar_low_utilization_ratio) ||
                               (metrics.parallel_tasks > 0 &&
                                static_cast<int>(metrics.parallel_tasks) < 2 * eff_threads);
    if (!underutilized) {
        return;
    }

    const StageScheduleSpec &st0 = orig->stages[0];

    // Fuse top two outer dims into a single parallel loop to eliminate task starvation.
    if (st0.fuses.empty() && st0.reorder_vars.size() >= 3) {
        const std::string &v_inner = st0.reorder_vars[st0.reorder_vars.size() - 2];
        const std::string &v_outer = st0.reorder_vars.back();
        const LoopAnnotation a_inner = get_loop_annotation(st0, v_inner);
        const LoopAnnotation a_outer = get_loop_annotation(st0, v_outer);
        if (a_inner == LoopAnnotation::Serial &&
            (a_outer == LoopAnnotation::Parallel || a_outer == LoopAnnotation::Serial) &&
            !is_var_referenced_externally(base_tree, node.name, v_inner) &&
            !is_var_referenced_externally(base_tree, node.name, v_outer)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &mst = fs->stages[0];
                const std::string par_fused = v_outer + "_cegar_par";
                set_loop_annotation(mst, v_outer, LoopAnnotation::Serial);
                mst.fuses.push_back(FuseDirective{v_inner, v_outer, par_fused});
                mst.reorder_vars.pop_back();
                mst.reorder_vars.back() = par_fused;
                set_loop_annotation(mst, par_fused, LoopAnnotation::Parallel);
                out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
            }
        }
    }

    // Switch pure-stage split TailStrategy from GuardWithIf to ShiftInwards when safe.
    if (st0.stage_index == 0 && !target.has_feature(Target::TSAN)) {
        for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
            const SplitDirective &sp = st0.splits[sp_i];
            if (sp.is_rvar || sp.tail != TailStrategy::GuardWithIf) {
                continue;
            }
            int64_t dim_ext = 0;
            for (const DimBound &db : node.root_bounds) {
                if (db.var == sp.old_var) {
                    dim_ext = db.extent_est;
                    break;
                }
            }
            if (dim_ext < 2 * static_cast<int64_t>(sp.factor)) {
                continue;
            }
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->stages[0].splits[sp_i].tail = TailStrategy::ShiftInwards;
                out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
            }
        }
    }

    // Pad internal buffer innermost storage stride to cache-line multiples to prevent false sharing.
    const int elem_bytes = (std::max)(1, !node.output_types.empty() ? node.output_types[0].bytes() : 4);
    const int natural_v = (std::max)(2, !node.output_types.empty() ?
                                            hw.simd.natural_lanes(node.output_types[0]) :
                                            4);
    const int cache_line_elems = (std::max)(natural_v,
                                            (hw.cache_hierarchy.cache_line_bytes > 0 ?
                                                 hw.cache_hierarchy.cache_line_bytes :
                                                 64) /
                                                elem_bytes);
    if (!node.is_output && !node.root_bounds.empty() && orig->align_modulus < cache_line_elems) {
        ScheduleTree cand = base_tree;
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->align_dim_var = !fs->storage_order.empty() ? fs->storage_order[0] : node.root_bounds[0].var;
            fs->align_modulus = cache_line_elems;
            out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
        }
    }
}

// CEGAR Symptom B (Scalarization / Vector Register Pressure): Hoists scalarized `ComputeAt`
// producers outward into `StoreAtComputeAt` and snaps widened vector splits back to `natural_v`.
void propose_cegar_vector_register_repairs(const ScheduleTree &base_tree,
                                           const FuncNode &node,
                                           const FuncProfileMetrics &metrics,
                                           const Target &target,
                                           const HardwareProfile &hw,
                                           const SearchTuningConfig &stune,
                                           double alu_per_byte,
                                           std::vector<ProposedNeighbor> &out) {
    if (node.is_extern) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }

    const bool is_scalarized = !target.has_gpu_feature() &&
                               (metrics.vector_loads == 0 && metrics.vector_stores == 0 &&
                                metrics.scalar_stores > 0);
    const bool high_alu = (metrics.bytes_loaded + metrics.bytes_stored > 0) &&
                          (alu_per_byte > stune.cegar_high_alu_per_byte);
    if (!is_scalarized && !high_alu) {
        return;
    }

    // Hoist scalarized ComputeAt producer one loop outward (`StoreAtComputeAt`).
    if (is_scalarized && !node.is_output &&
        orig->placement == PlacementKind::ComputeAt &&
        !orig->compute_at_func.empty() && !orig->compute_at_var.empty()) {
        const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
        if (cons != nullptr && !cons->stages.empty()) {
            const auto &rvars = cons->stages[0].reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
            if (it != rvars.end() && (it + 1) != rvars.end()) {
                const std::string outer_var = *(it + 1);
                if (!is_fused_source_var(cons->stages[0], outer_var)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->placement = PlacementKind::StoreAtComputeAt;
                        fs->store_at_func = orig->compute_at_func;
                        fs->store_at_var = rvars.back();
                        fs->compute_at_var = outer_var;
                        fs->hoist_storage = true;
                        fs->memory_type = MemoryType::Auto;
                        out.push_back(ProposedNeighbor{
                            std::move(cand), node.subgraph_id, {node.name, orig->compute_at_func}, 0.0});
                    }
                }
            }
        }
    }

    if (target.has_gpu_feature()) {
        return;
    }

    // Snap widened vector split (`2V`, `4V`) down to `natural_v` to relieve register spills.
    const int natural_v = (std::max)(2, !node.output_types.empty() ?
                                            hw.simd.natural_lanes(node.output_types[0]) :
                                            4);
    const StageScheduleSpec &st0 = orig->stages[0];
    for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
        const SplitDirective &sp = st0.splits[sp_i];
        if (sp.is_rvar || get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
            sp.factor <= natural_v || min_downstream_split_factor(st0, sp.inner_var) != 1) {
            continue;
        }
        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->stages[0].splits[sp_i].factor = natural_v;
            if (fs->tile_x == sp.factor) {
                fs->tile_x = natural_v;
            }
            out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
        }
        break;
    }
}

// CEGAR Symptom C (Memory Locality / Cache-TLB Stall): Injects an outer L2 X-tile split
// (`16 * V`) on wide scanline `ComputeRoot` stages when observed ALU/byte intensity is low.
void propose_cegar_locality_repairs(const ScheduleTree &base_tree,
                                    const FuncNode &node,
                                    const FuncProfileMetrics &metrics,
                                    const Target &target,
                                    const HardwareProfile &hw,
                                    const SearchTuningConfig &stune,
                                    double alu_per_byte,
                                    std::vector<ProposedNeighbor> &out) {
    if (node.is_extern || target.has_gpu_feature()) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement != PlacementKind::ComputeRoot || orig->stages.empty()) {
        return;
    }
    if (metrics.bytes_loaded + metrics.bytes_stored == 0 ||
        alu_per_byte >= stune.cegar_low_alu_per_byte) {
        return;
    }

    const int natural_v = (std::max)(2, !node.output_types.empty() ?
                                            hw.simd.natural_lanes(node.output_types[0]) :
                                            4);
    if (node.root_bounds.empty() || node.root_bounds[0].extent_est < natural_v * 32) {
        return;
    }

    const StageScheduleSpec &st0 = orig->stages[0];
    const std::string &x_var = node.root_bounds[0].var;
    for (size_t sp_i = 0; sp_i < st0.splits.size(); ++sp_i) {
        const SplitDirective &sp = st0.splits[sp_i];
        if (sp.is_rvar || sp.old_var != x_var ||
            get_loop_annotation(st0, sp.inner_var) != LoopAnnotation::Vectorize ||
            is_fused_source_var(st0, sp.outer_var) ||
            is_var_referenced_externally(base_tree, node.name, sp.outer_var)) {
            continue;
        }

        const int sub_factor = (std::max)(2, stune.cegar_l2_subtile_factor);
        if (node.root_bounds[0].extent_est >= static_cast<int64_t>(sp.factor * sub_factor * 2)) {
            ScheduleTree cand = base_tree;
            clear_compute_with_links(cand, node.name);
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &mst = fs->stages[0];
                const std::string x_out = sp.outer_var + "_l2o";
                const std::string x_in = sp.outer_var + "_l2i";
                SplitDirective l2_sp;
                l2_sp.old_var = sp.outer_var;
                l2_sp.outer_var = x_out;
                l2_sp.inner_var = x_in;
                l2_sp.factor = sub_factor;
                l2_sp.tail = st0.stage_index == 0 ? TailStrategy::ShiftInwards : TailStrategy::GuardWithIf;
                l2_sp.is_rvar = false;
                mst.splits.push_back(l2_sp);

                std::vector<std::string> nr;
                for (const std::string &rv : mst.reorder_vars) {
                    if (rv == sp.outer_var) {
                        nr.push_back(x_in);
                        nr.push_back(x_out);
                    } else {
                        nr.push_back(rv);
                    }
                }
                mst.reorder_vars = std::move(nr);
                for (LoopBinding &lb : mst.bindings) {
                    if (lb.var == sp.outer_var && lb.annotation == LoopAnnotation::Parallel) {
                        lb.var = x_out;
                    }
                }
                fs->tile_x = sp.factor * sub_factor;
                out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
            }
        }
        break;
    }
}

// Hoists non-output producers suffering excess redundant recomputation (`points_computed >
// recompute_hoist_ratio * points_required_at_root`) to sliding-window `StoreAtComputeAt` or `ComputeRoot`.
void propose_recompute_neighbors(const ScheduleTree &base_tree,
                                 const ScheduleTree &baseline_tree,
                                 const FuncNode &node,
                                 const FuncProfileMetrics &metrics,
                                 const Target &target,
                                 double recompute_hoist_ratio,
                                 std::vector<ProposedNeighbor> &out) {
    if (node.is_output || node.is_extern) {
        return;
    }
    if (metrics.points_required_at_root == 0 ||
        static_cast<double>(metrics.points_computed) <=
            recompute_hoist_ratio * static_cast<double>(metrics.points_required_at_root)) {
        return;
    }

    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr) {
        return;
    }

    // Promote ComputeAt -> StoreAtComputeAt (sliding window with hoist_storage = true).
    if (orig->placement == PlacementKind::ComputeAt &&
        !orig->compute_at_func.empty() &&
        !orig->compute_at_var.empty() &&
        !target.has_gpu_feature()) {
        const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
        if (cons != nullptr && !cons->stages.empty()) {
            const auto &rvars = cons->stages[0].reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
            if (it != rvars.end() && (it + 1) != rvars.end()) {
                const std::string outer_store_var = *(it + 1);
                if (!is_fused_source_var(cons->stages[0], outer_store_var)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->placement = PlacementKind::StoreAtComputeAt;
                        fs->store_at_func = orig->compute_at_func;
                        fs->store_at_var = outer_store_var;
                        fs->hoist_storage = true;
                        if (fs->memory_type == MemoryType::Stack || fs->memory_type == MemoryType::Register) {
                            fs->memory_type = MemoryType::Auto;
                        }
                        out.push_back(ProposedNeighbor{
                            std::move(cand), node.subgraph_id, {node.name, orig->compute_at_func}, 0.0});
                    }
                }
            }
        }
    }

    // Promote to ComputeRoot using clean hardware-legal baseline root stage schedule when unattached.
    if (orig->placement == PlacementKind::ComputeRoot) {
        return;
    }
    const FuncScheduleSpec *root_template = baseline_tree.find_func(node.name);
    if (root_template == nullptr) {
        return;
    }

    ScheduleTree cand = base_tree;
    clear_compute_with_links(cand, node.name);
    std::set<std::string> mutated = {node.name};
    if (!orig->compute_at_func.empty()) {
        mutated.insert(orig->compute_at_func);
    }

    if (!has_upstream_attached_producers(cand, node.name)) {
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            *fs = *root_template;
            out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, std::move(mutated), 0.0});
        }
        return;
    }

    if (!target.has_gpu_feature() && !orig->stages.empty()) {
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->placement = PlacementKind::ComputeRoot;
            fs->compute_at_func.clear();
            fs->compute_at_var.clear();
            fs->store_at_func.clear();
            fs->store_at_var.clear();
            fs->hoist_storage = false;
            fs->fold_storage.reset();
            fs->memory_type = MemoryType::Auto;
            if (!fs->stages[0].reorder_vars.empty()) {
                const std::string &outermost = fs->stages[0].reorder_vars.back();
                if (get_loop_annotation(fs->stages[0], outermost) == LoopAnnotation::Serial) {
                    set_loop_annotation(fs->stages[0], outermost, LoopAnnotation::Parallel);
                }
            }
            out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, std::move(mutated), 0.0});
        }
    }
}

// Moves a producer one legal loop deeper into its consumer (including pure or reduction stages)
// when Halide's inward-fusion profiler oracle confirms bounded work growth.
void propose_inward_fusion_neighbors(const ScheduleTree &base_tree,
                                     const FuncNode &node,
                                     const FuncProfileMetrics &metrics,
                                     const Target &target,
                                     double inward_fusion_max_growth,
                                     std::vector<ProposedNeighbor> &out) {
    if (node.is_output || node.is_extern) {
        return;
    }
    const uint64_t prod_req = (std::max)(uint64_t{1}, metrics.points_required_at_production);
    if (metrics.points_required_inwards == 0 ||
        static_cast<double>(metrics.points_required_inwards) >
            inward_fusion_max_growth * static_cast<double>(prod_req)) {
        return;
    }

    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr) {
        return;
    }

    // Move existing ComputeAt / StoreAtComputeAt one legal loop deeper on its consumer.
    if ((orig->placement == PlacementKind::ComputeAt ||
         orig->placement == PlacementKind::StoreAtComputeAt) &&
        !orig->compute_at_func.empty() &&
        !orig->compute_at_var.empty()) {
        const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
        if (cons == nullptr) {
            return;
        }
        for (const StageScheduleSpec &cst : cons->stages) {
            const auto &rvars = cst.reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
            if (it == rvars.end() || it == rvars.begin()) {
                continue;
            }

            for (auto cand_it = it - 1;; --cand_it) {
                const std::string &deeper_var = *cand_it;
                const LoopAnnotation ann = get_loop_annotation(cst, deeper_var);
                const bool legal_cpu = (ann != LoopAnnotation::Vectorize && ann != LoopAnnotation::GPULane);
                const bool legal_gpu = !target.has_gpu_feature() ||
                                       (ann != LoopAnnotation::GPUThread && ann != LoopAnnotation::GPULane);
                if (legal_cpu && legal_gpu && !is_fused_source_var(cst, deeper_var)) {
                    ScheduleTree cand = base_tree;
                    clear_compute_with_links(cand, node.name);
                    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                        fs->compute_at_var = deeper_var;
                        out.push_back(ProposedNeighbor{
                            std::move(cand), node.subgraph_id, {node.name, orig->compute_at_func}, 0.0});
                    }
                    return;
                }
                if (cand_it == rvars.begin()) {
                    break;
                }
            }
        }
        return;
    }

    // Move single-consumer CPU ComputeRoot into the consumer's outermost loop (including soft cuts).
    const bool hard_cut = is_hard_semantic_cut_node(node);
    if (orig->placement != PlacementKind::ComputeRoot ||
        hard_cut ||
        node.consumers.size() != 1 ||
        target.has_gpu_feature()) {
        return;
    }

    const std::string &cons_name = node.consumers[0];
    const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
    if (cons == nullptr || cons->placement == PlacementKind::ComputeInline ||
        cons->stages.empty() || cons->stages[0].reorder_vars.size() < 2) {
        return;
    }

    const std::string &outer_var = cons->stages[0].reorder_vars.back();
    const LoopAnnotation ann = get_loop_annotation(cons->stages[0], outer_var);
    if (ann == LoopAnnotation::Vectorize || is_fused_source_var(cons->stages[0], outer_var)) {
        return;
    }

    ScheduleTree cand = base_tree;
    clear_compute_with_links(cand, node.name);
    if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
        fs->placement = PlacementKind::ComputeAt;
        fs->compute_at_func = cons_name;
        fs->compute_at_var = outer_var;
        fs->hoist_storage = true;
        if (ann == LoopAnnotation::Parallel) {
            for (StageScheduleSpec &st : fs->stages) {
                for (LoopBinding &lb : st.bindings) {
                    if (lb.annotation == LoopAnnotation::Parallel) {
                        lb.annotation = LoopAnnotation::Serial;
                    }
                }
            }
        }
        out.push_back(ProposedNeighbor{
            std::move(cand), node.subgraph_id, {node.name, cons_name}, 0.0});
    }
}

// Invariant 5 (Per-Node Consumer LCA Ancestor-Chain Search) — Independent Producer Walker.
// Approach: Decouples bottleneck producers from subgraph-uniform placement levels by proposing
//   independent outward and inward `compute_at` steps across all legal loop scopes of the
//   consumer stage (`xi/tx <-> xo/xti <-> yi <-> rvar/ro <-> par/bx <-> root`).
// Key Points:
//   - Enables mixed multi-level schedules (e.g., outer-tile `tx` reuse on upstream patch differences
//     paired with inner-vector `x` accumulation on downstream reductions) without exponential
//     combinatorial enumeration in Phase 2.
//   - Every proposed neighbor is subsequently legalized via `enforce_schedule_legality` and
//     filtered by `Pruner` before surrogate ranking.
void propose_lca_chain_placement_neighbors(const ScheduleTree &base_tree,
                                           const FuncGraphInfo &dag,
                                           const FuncNode &node,
                                           const Target &target,
                                           std::vector<ProposedNeighbor> &out) {
    const bool hard_cut = node.is_output || node.is_extern ||
                          node.pyramid_octave >= 1 ||
                          node.cut_reason == "multiscale_boundary" ||
                          node.cut_reason == "histogram_scatter" ||
                          node.cut_reason == "sequential_recurrence" ||
                          node.cut_reason == "data_dependent_gather";
    if (hard_cut) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline) {
        return;
    }

    if ((orig->placement == PlacementKind::ComputeAt ||
         orig->placement == PlacementKind::StoreAtComputeAt) &&
        !orig->compute_at_func.empty() &&
        !orig->compute_at_var.empty()) {
        const FuncScheduleSpec *cons = base_tree.find_func(orig->compute_at_func);
        if (cons == nullptr) {
            return;
        }
        for (const StageScheduleSpec &cst : cons->stages) {
            const auto &rvars = cst.reorder_vars;
            auto it = std::find(rvars.begin(), rvars.end(), orig->compute_at_var);
            if (it == rvars.end()) {
                continue;
            }
            const int cur_pos = static_cast<int>(std::distance(rvars.begin(), it));

            // Propose outward steps along the consumer loop chain (reducing recomputation).
            int outward_added = 0;
            for (int k = cur_pos + 1; k < static_cast<int>(rvars.size()) && outward_added < 3; ++k) {
                const std::string &outer_v = rvars[static_cast<size_t>(k)];
                if (is_fused_source_var(cst, outer_v)) {
                    continue;
                }
                const LoopAnnotation ann = get_loop_annotation(cst, outer_v);
                if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane) {
                    continue;
                }
                if (target.has_gpu_feature() && ann == LoopAnnotation::GPUBlock) {
                    // Halide forbids `compute_at`/`store_at` between nested `GPUBlock` loops; only the
                    // innermost `GPUBlock` loop in `rvars` is a legal block-level attachment point.
                    bool has_inner_gpu_block = false;
                    for (int bk = 0; bk < k; ++bk) {
                        if (get_loop_annotation(cst, rvars[static_cast<size_t>(bk)]) == LoopAnnotation::GPUBlock) {
                            has_inner_gpu_block = true;
                            break;
                        }
                    }
                    if (has_inner_gpu_block) {
                        continue;
                    }
                }
                ScheduleTree cand = base_tree;
                clear_compute_with_links(cand, node.name);
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->placement = PlacementKind::ComputeAt;
                    fs->compute_at_var = outer_v;
                    fs->store_at_func.clear();
                    fs->store_at_var.clear();
                    fs->fold_storage.reset();
                    fs->bound_extents.clear();
                    fs->hoist_storage = !target.has_gpu_feature();
                    fs->memory_type = target.has_gpu_feature() ? MemoryType::GPUShared : MemoryType::Auto;
                    out.push_back(ProposedNeighbor{
                        std::move(cand), node.subgraph_id, {node.name, orig->compute_at_func}, 0.0});
                    ++outward_added;
                }
            }

            // Propose inward steps along the consumer loop chain (shrinking live cache footprint).
            int inward_added = 0;
            for (int k = cur_pos - 1; k >= 0 && inward_added < 2; --k) {
                const std::string &inner_v = rvars[static_cast<size_t>(k)];
                if (is_fused_source_var(cst, inner_v)) {
                    continue;
                }
                const LoopAnnotation ann = get_loop_annotation(cst, inner_v);
                if (ann == LoopAnnotation::Vectorize || ann == LoopAnnotation::GPULane ||
                    ann == LoopAnnotation::Unroll) {
                    continue;
                }
                if (target.has_gpu_feature() && ann == LoopAnnotation::GPUThread &&
                    (orig->memory_type == MemoryType::Register || node.stages.size() >= 2)) {
                    continue;
                }
                ScheduleTree cand = base_tree;
                clear_compute_with_links(cand, node.name);
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->compute_at_var = inner_v;
                    fs->bound_extents.clear();
                    if (target.has_gpu_feature() && ann == LoopAnnotation::GPUThread) {
                        fs->memory_type = MemoryType::Auto;
                    } else if (fs->memory_type == MemoryType::Stack ||
                               fs->memory_type == MemoryType::Register) {
                        fs->memory_type = MemoryType::Auto;
                    }
                    out.push_back(ProposedNeighbor{
                        std::move(cand), node.subgraph_id, {node.name, orig->compute_at_func}, 0.0});
                    ++inward_added;
                }
            }
            break;
        }
        return;
    }

    if (orig->placement == PlacementKind::ComputeRoot) {
        const auto sites = collect_effective_read_sites(dag, base_tree, node.topo_index);
        if (sites.empty()) {
            return;
        }
        const int first_cons_idx = sites[0].first;
        for (const auto &[c_idx, _] : sites) {
            if (c_idx != first_cons_idx) {
                return;
            }
        }
        const std::string &cons_name = dag.nodes[first_cons_idx].name;
        const FuncScheduleSpec *cons = base_tree.find_func(cons_name);
        if (cons == nullptr || cons->placement == PlacementKind::ComputeInline ||
            cons->stages.empty()) {
            return;
        }
        for (int k = static_cast<int>(cons->stages[0].reorder_vars.size()) - 1; k >= 0; --k) {
            const std::string &cand_v = cons->stages[0].reorder_vars[static_cast<size_t>(k)];
            const LoopAnnotation ann = get_loop_annotation(cons->stages[0], cand_v);
            if ((!target.has_gpu_feature() && ann == LoopAnnotation::Parallel) ||
                (target.has_gpu_feature() && ann == LoopAnnotation::GPUBlock)) {
                ScheduleTree cand = base_tree;
                clear_compute_with_links(cand, node.name);
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->placement = PlacementKind::ComputeAt;
                    fs->compute_at_func = cons_name;
                    fs->compute_at_var = cand_v;
                    fs->hoist_storage = !target.has_gpu_feature();
                    fs->memory_type = target.has_gpu_feature() ? MemoryType::GPUShared : MemoryType::Auto;
                    out.push_back(ProposedNeighbor{
                        std::move(cand), node.subgraph_id, {node.name, cons_name}, 0.0});
                }
                break;
            }
        }
    }
}

// Proposes placement transitions (outward recompute hoisting, inward consumer/RDom loop fusion,
// and per-node LCA ancestor-chain steps) when `node`'s placement is unlocked.
void propose_placement_and_rdom_neighbors(const ScheduleTree &base_tree,
                                          const ScheduleTree &baseline_tree,
                                          const FuncGraphInfo &dag,
                                          const FuncNode &node,
                                          const FuncProfileMetrics &metrics,
                                          const Target &target,
                                          const SearchTuningConfig &stune,
                                          std::vector<ProposedNeighbor> &out) {
    propose_recompute_neighbors(base_tree, baseline_tree, node, metrics, target,
                                stune.cegar_recompute_ratio, out);
    propose_inward_fusion_neighbors(base_tree, node, metrics, target,
                                    stune.cegar_inward_max_growth, out);
    propose_lca_chain_placement_neighbors(base_tree, dag, node, target, out);
}

// Varies `node`'s X-tile split factor by `{0.5x, 2x}`, returning the matched split index (or -1).
int propose_tile_x_neighbors(const ScheduleTree &base_tree,
                             const FuncScheduleSpec &orig,
                             const FuncNode &node,
                             const std::string &dim_x,
                             int natural_v,
                             const Target &target,
                             const HardwareProfile &hw,
                             std::vector<ProposedNeighbor> &out) {
    const StageScheduleSpec &st0 = orig.stages[0];
    int tx_split_idx = -1;
    for (size_t i = 0; i < st0.splits.size(); ++i) {
        const SplitDirective &sp = st0.splits[i];
        if (!sp.is_rvar && (sp.old_var == dim_x || (orig.tile_x > 1 && sp.factor == orig.tile_x))) {
            tx_split_idx = static_cast<int>(i);
            break;
        }
    }
    if (tx_split_idx < 0) {
        return -1;
    }

    const SplitDirective &tx_sp = st0.splits[static_cast<size_t>(tx_split_idx)];
    const int old_tx = tx_sp.factor;
    const LoopAnnotation inner_ann = get_loop_annotation(st0, tx_sp.inner_var);
    const int downstream_min = min_downstream_split_factor(st0, tx_sp.inner_var);
    const int min_tx = (std::max)(downstream_min,
                                  inner_ann == LoopAnnotation::Vectorize ? natural_v : 2);

    for (int new_tx : {old_tx / 2, old_tx * 2}) {
        if (new_tx < min_tx || new_tx > 1024 || new_tx == old_tx) {
            continue;
        }
        if (downstream_min > 1 && (new_tx % downstream_min) != 0) {
            continue;
        }
        if (target.has_gpu_feature() && inner_ann == LoopAnnotation::GPUThread) {
            const int cur_ty = (std::max)(1, orig.tile_y);
            if (new_tx * cur_ty > (std::max)(64, hw.gpu.max_threads_per_threadgroup)) {
                continue;
            }
        }

        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->stages[0].splits[static_cast<size_t>(tx_split_idx)].factor = new_tx;
            fs->tile_x = new_tx;
            if (new_tx > old_tx && fs->memory_type == MemoryType::Stack) {
                fs->memory_type = MemoryType::Auto;
            }
            if (fs->fold_storage.has_value() && fs->fold_storage->dim_var == dim_x &&
                fs->fold_storage->factor > 0) {
                fs->fold_storage->factor = (std::max)(fs->fold_storage->factor, new_tx * 2);
            }
            out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
        }
    }
    return tx_split_idx;
}

// Varies `node`'s Y-tile split factor by `{0.5x, 2x}` (skipping `tx_split_idx`).
void propose_tile_y_neighbors(const ScheduleTree &base_tree,
                              const FuncScheduleSpec &orig,
                              const FuncNode &node,
                              const std::string &dim_y,
                              int tx_split_idx,
                              const Target &target,
                              const HardwareProfile &hw,
                              std::vector<ProposedNeighbor> &out) {
    const StageScheduleSpec &st0 = orig.stages[0];
    int ty_split_idx = -1;
    for (size_t i = 0; i < st0.splits.size(); ++i) {
        if (static_cast<int>(i) == tx_split_idx) {
            continue;
        }
        const SplitDirective &sp = st0.splits[i];
        if (!sp.is_rvar && (sp.old_var == dim_y || (orig.tile_y > 1 && sp.factor == orig.tile_y))) {
            ty_split_idx = static_cast<int>(i);
            break;
        }
    }
    if (ty_split_idx < 0) {
        return;
    }

    const SplitDirective &ty_sp = st0.splits[static_cast<size_t>(ty_split_idx)];
    const int old_ty = ty_sp.factor;
    const LoopAnnotation inner_ann = get_loop_annotation(st0, ty_sp.inner_var);
    const int min_ty = (std::max)(1, min_downstream_split_factor(st0, ty_sp.inner_var));

    for (int new_ty : {(std::max)(1, old_ty / 2), old_ty * 2}) {
        if (new_ty < min_ty || new_ty > 256 || new_ty == old_ty) {
            continue;
        }
        if (target.has_gpu_feature() && inner_ann == LoopAnnotation::GPUThread) {
            const int cur_tx = (std::max)(1, orig.tile_x);
            if (cur_tx * new_ty > (std::max)(64, hw.gpu.max_threads_per_threadgroup)) {
                continue;
            }
        }

        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, node.name);
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->stages[0].splits[static_cast<size_t>(ty_split_idx)].factor = new_ty;
            fs->tile_y = new_ty;
            if (new_ty > old_ty && fs->memory_type == MemoryType::Stack) {
                fs->memory_type = MemoryType::Auto;
            }
            if (fs->fold_storage.has_value() && fs->fold_storage->dim_var == dim_y &&
                fs->fold_storage->factor > 0) {
                fs->fold_storage->factor = (std::max)(fs->fold_storage->factor, new_ty * 2);
            }
            out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
        }
    }
}

// Varies the inner unroll factor in `{1, 2, 4}` on the active stage (final reduction update stage
// if present, otherwise pure stage 0), skipping sequential/non-associative RVars.
void propose_active_stage_unroll_neighbors(const ScheduleTree &base_tree,
                                           const FuncScheduleSpec &orig,
                                           const FuncNode &node,
                                           bool only_rvar_splits,
                                           std::vector<ProposedNeighbor> &out) {
    const size_t target_stage_pos = orig.stages.size() > 1 ? (orig.stages.size() - 1) : 0;
    const StageScheduleSpec &active_st = orig.stages[target_stage_pos];

    int existing_unroll_split = -1;
    std::string existing_unroll_var;
    for (size_t i = 0; i < active_st.splits.size(); ++i) {
        const SplitDirective &sp = active_st.splits[i];
        if (only_rvar_splits && !sp.is_rvar) {
            continue;
        }
        if (get_loop_annotation(active_st, sp.inner_var) == LoopAnnotation::Unroll &&
            min_downstream_split_factor(active_st, sp.inner_var) == 1) {
            existing_unroll_split = static_cast<int>(i);
            existing_unroll_var = sp.inner_var;
            break;
        }
    }

    for (int u : {1, 2, 4}) {
        if (u == orig.unroll_factor) {
            continue;
        }

        if (existing_unroll_split >= 0) {
            ScheduleTree cand = base_tree;
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &st = fs->stages[target_stage_pos];
                if (u == 1) {
                    set_loop_annotation(st, existing_unroll_var, LoopAnnotation::Serial);
                } else {
                    st.splits[static_cast<size_t>(existing_unroll_split)].factor = u;
                    set_loop_annotation(st, existing_unroll_var, LoopAnnotation::Unroll);
                }
                fs->unroll_factor = u;
                out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
            }
            continue;
        }

        if (u <= 1) {
            continue;
        }

        for (const std::string &rv : active_st.reorder_vars) {
            if (get_loop_annotation(active_st, rv) != LoopAnnotation::Serial ||
                is_fused_source_var(active_st, rv) ||
                is_var_referenced_externally(base_tree, node.name, rv)) {
                continue;
            }

            bool is_rvar = false;
            bool is_seq_rvar = false;
            classify_stage_loop_rvar(node, active_st.stage_index, rv, is_rvar, is_seq_rvar);
            if (is_seq_rvar || (only_rvar_splits && !is_rvar)) {
                continue;
            }

            ScheduleTree cand = base_tree;
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                StageScheduleSpec &st = fs->stages[target_stage_pos];
                const std::string u_outer = rv + "_cd_uo";
                const std::string u_inner = rv + "_cd_ui";

                SplitDirective sp;
                sp.old_var = rv;
                sp.outer_var = u_outer;
                sp.inner_var = u_inner;
                sp.factor = u;
                sp.tail = TailStrategy::GuardWithIf;
                sp.is_rvar = is_rvar;
                st.splits.push_back(sp);

                std::vector<std::string> new_reorder;
                new_reorder.reserve(st.reorder_vars.size() + 1);
                for (const std::string &v : st.reorder_vars) {
                    if (v == rv) {
                        new_reorder.push_back(u_inner);
                        new_reorder.push_back(u_outer);
                    } else {
                        new_reorder.push_back(v);
                    }
                }
                st.reorder_vars = std::move(new_reorder);
                set_loop_annotation(st, u_inner, LoopAnnotation::Unroll, is_rvar);
                fs->unroll_factor = u;
                out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0});
            }
            break;
        }
    }
}

// Proposes spatial X/Y tile-factor adjustments and active-stage pure/RVar unroll-factor neighbors.
void propose_tile_and_unroll_neighbors(const ScheduleTree &base_tree,
                                       const FuncNode &node,
                                       const Target &target,
                                       const HardwareProfile &hw,
                                       std::vector<ProposedNeighbor> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (orig == nullptr || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }
    if (node.stages.empty() || node.stages[0].pure_dims.empty()) {
        return;
    }

    const int natural_v = !node.output_types.empty() ?
                              hw.simd.natural_lanes(node.output_types[0]) :
                              4;
    bool has_gpu_block_reg_link =
        target.has_gpu_feature() && orig->memory_type == MemoryType::Register;
    if (target.has_gpu_feature() && !has_gpu_block_reg_link) {
        for (const FuncScheduleSpec &fs : base_tree.funcs) {
            if (fs.placement == PlacementKind::ComputeAt &&
                fs.compute_at_func == node.name &&
                fs.memory_type == MemoryType::Register) {
                has_gpu_block_reg_link = true;
                break;
            }
        }
    }
    if (!has_gpu_block_reg_link) {
        const std::string &dim_x = node.stages[0].pure_dims[0].var;
        const int tx_split_idx = propose_tile_x_neighbors(
            base_tree, *orig, node, dim_x, natural_v, target, hw, out);

        if (node.stages[0].pure_dims.size() >= 2) {
            const std::string &dim_y = node.stages[0].pure_dims[1].var;
            propose_tile_y_neighbors(base_tree, *orig, node, dim_y, tx_split_idx, target, hw, out);
        }
    }

    propose_active_stage_unroll_neighbors(base_tree, *orig, node, has_gpu_block_reg_link, out);
}

// Predicts whole-pipeline runtime (in ns) for `prop` by combining GP/EI candidate scores on
// mutated stages with fitted surrogate predictions (using cached `best_metrics`) on unchanged stages.
double predict_tree_ns(const SurrogateModel &surrogate,
                       const ProposedNeighbor &prop,
                       const FuncGraphInfo &dag,
                       const std::map<std::string, FuncProfileMetrics> &best_metrics,
                       const HardwareProfile &hw) {
    double total_ns = 0.0;
    for (const FuncNode &node : dag.nodes) {
        const FuncScheduleSpec *spec = prop.tree.find_func(node.name);
        if (spec == nullptr || spec->placement == PlacementKind::ComputeInline) {
            continue;
        }
        const bool is_mutated = prop.mutated_funcs.count(node.name) > 0;
        const FuncProfileMetrics *m_ptr = nullptr;
        if (!is_mutated) {
            auto it = best_metrics.find(node.name);
            if (it != best_metrics.end()) {
                m_ptr = &it->second;
            }
        }
        const auto feat = SurrogateModel::extract_features(*spec, node, m_ptr, hw);
        if (is_mutated) {
            total_ns += surrogate.predict_func_candidate_score_ns(node.name, *spec, feat);
        } else {
            total_ns += surrogate.predict_ns(feat);
        }
    }
    return total_ns;
}

// Returns up to `max_bottlenecks` non-extern DAG node indices ordered by descending profiled
// time (`time_ns + device_copy_time_ns`), with scaled Roofline lower-bound fallback when unmeasured.
std::vector<int> rank_bottleneck_func_indices(
    const FuncGraphInfo &dag,
    const ScheduleTree &best_tree,
    const std::map<std::string, FuncProfileMetrics> &best_metrics,
    int max_bottlenecks) {
    struct BottleneckEntry {
        int node_idx = 0;
        double cost_ns = 0.0;
    };
    std::vector<BottleneckEntry> ranked;
    ranked.reserve(dag.nodes.size());

    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        const FuncNode &node = dag.nodes[i];
        if (node.is_extern) {
            continue;
        }
        double cost = 0.0;
        auto mit = best_metrics.find(node.name);
        if (mit != best_metrics.end()) {
            cost = mit->second.time_ns + mit->second.device_copy_time_ns;
        }
        if (cost <= 0.0) {
            const FuncScheduleSpec *spec = best_tree.find_func(node.name);
            if (spec != nullptr && spec->placement != PlacementKind::ComputeInline) {
                cost = spec->est_roofline_ns * 1e-3;
            }
        }
        if (cost > 0.0) {
            ranked.push_back(BottleneckEntry{static_cast<int>(i), cost});
        }
    }

    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const BottleneckEntry &a, const BottleneckEntry &b) {
                         return a.cost_ns > b.cost_ns;
                     });

    const size_t keep = (std::min)(static_cast<size_t>((std::max)(1, max_bottlenecks)), ranked.size());
    std::vector<int> indices;
    indices.reserve(keep);
    for (size_t i = 0; i < keep; ++i) {
        indices.push_back(ranked[i].node_idx);
    }
    return indices;
}

// Law 5 (`CloneSoftCut` Rewrite Operator): Dissolves a multi-consumer `ComputeRoot` soft cut
// (`!is_hard_semantic_cut_node`, single pure stage, low arithmetic intensity) by attaching
// `Func::clone_in` handles on secondary consumer branches (`1 .. m-1`) and fusing or inlining
// the primary producer into consumer branch `0` to eliminate full-frame DRAM round-trips.
void propose_soft_cut_clone_in_rewrites(const ScheduleTree &base_tree,
                                        const FuncGraphInfo &dag,
                                        const FuncNode &focus_node,
                                        const Target &target,
                                        const HardwareProfile &hw,
                                        const GrammarTuningConfig &gtune,
                                        std::vector<ProposedNeighbor> &out) {
    if (gtune.clone_in_max_consumers < 2) {
        return;
    }

    std::vector<int> candidate_indices = {focus_node.topo_index};
    std::set<int> seen_cand = {focus_node.topo_index};
    for (const std::string &pname : focus_node.producers) {
        if (const FuncNode *pn = dag.find_node(pname)) {
            if (seen_cand.insert(pn->topo_index).second) {
                candidate_indices.push_back(pn->topo_index);
            }
            for (const std::string &gpname : pn->producers) {
                if (const FuncNode *gpn = dag.find_node(gpname)) {
                    if (seen_cand.insert(gpn->topo_index).second) {
                        candidate_indices.push_back(gpn->topo_index);
                    }
                }
            }
        }
    }

    const bool is_gpu = target.has_gpu_feature();
    const double ridge = (std::max)(1.0, hw.memory_system.ridge_point_flops_per_byte);

    for (int p_idx : candidate_indices) {
        if (p_idx < 0 || p_idx >= static_cast<int>(dag.nodes.size())) {
            continue;
        }
        const FuncNode &pnode = dag.nodes[p_idx];
        const FuncScheduleSpec *orig = base_tree.find_func(pnode.name);
        if (!orig || orig->placement != PlacementKind::ComputeRoot ||
            orig->has_lock(ScheduleLock::Placement) ||
            std::any_of(orig->virtual_nodes.begin(), orig->virtual_nodes.end(),
                        [](const VirtualStageSpec &vn) { return vn.kind == VirtualNodeKind::SplitCone; }) ||
            is_hard_semantic_cut_node(pnode) ||
            num_func_stages(pnode) != 1 ||
            any_outgoing_edge_has_gather(dag, pnode)) {
            continue;
        }
        bool non_inlineable_upstream = false;
        for (size_t ui = 0; ui < base_tree.funcs.size(); ++ui) {
            const FuncScheduleSpec &ufs = base_tree.funcs[ui];
            if ((ufs.placement == PlacementKind::ComputeAt ||
                 ufs.placement == PlacementKind::StoreAtComputeAt) &&
                (ufs.compute_at_func == pnode.name || ufs.store_at_func == pnode.name)) {
                if (!can_inline_func(dag.nodes[ui]) || ufs.has_lock(ScheduleLock::Placement)) {
                    non_inlineable_upstream = true;
                    break;
                }
            }
        }
        if (non_inlineable_upstream) {
            continue;
        }

        const size_t m = pnode.consumers.size();
        if (m < 2 || static_cast<int>(m) > gtune.clone_in_max_consumers) {
            continue;
        }
        const int64_t alu_ops = total_node_alu_ops(pnode);
        const double lhs_flops = static_cast<double>(m - 1) * static_cast<double>((std::max)(int64_t{1}, alu_ops));
        const double rhs_dram = ridge * static_cast<double>(m + 1) *
                                static_cast<double>((std::max)(1, pnode.bytes_per_point));
        if (lhs_flops >= rhs_dram) {
            continue;
        }

        // Resolve each direct consumer `dc_name` through `ComputeInline` chains to its single realized host.
        struct BranchTarget {
            std::string direct_caller;
            int host_idx = -1;
            std::string outer_var;
            std::string inner_var;
        };
        std::vector<BranchTarget> branches;
        bool all_resolved = true;
        std::set<int> distinct_hosts;

        for (const std::string &dc_name : pnode.consumers) {
            const FuncNode *dc_node = dag.find_node(dc_name);
            if (!dc_node || is_extern_func(*dc_node)) {
                all_resolved = false;
                break;
            }
            // Walk `ComputeInline` and nested `ComputeAt`/`StoreAtComputeAt` chains from `dc_node`
            // up to its enclosing `ComputeRoot` host.
            std::vector<int> q = {dc_node->topo_index};
            std::set<int> visited;
            std::set<int> root_hosts;
            while (!q.empty()) {
                const int cur = q.back();
                q.pop_back();
                if (!visited.insert(cur).second) {
                    continue;
                }
                const FuncScheduleSpec &cs = base_tree.funcs[cur];
                if (cs.placement == PlacementKind::ComputeInline) {
                    for (const std::string &nxt : dag.nodes[cur].consumers) {
                        if (const FuncNode *nn = dag.find_node(nxt)) {
                            q.push_back(nn->topo_index);
                        }
                    }
                } else if ((cs.placement == PlacementKind::ComputeAt ||
                            cs.placement == PlacementKind::StoreAtComputeAt) &&
                           !cs.compute_at_func.empty()) {
                    if (const FuncNode *an = dag.find_node(cs.compute_at_func)) {
                        q.push_back(an->topo_index);
                    }
                } else if (cs.placement == PlacementKind::ComputeRoot) {
                    root_hosts.insert(cur);
                }
            }
            if (root_hosts.size() != 1) {
                all_resolved = false;
                break;
            }
            const int h_idx = *root_hosts.begin();
            const FuncScheduleSpec &h_spec = base_tree.funcs[h_idx];
            if (is_extern_func(dag.nodes[h_idx]) || h_spec.stages.empty() ||
                h_spec.placement != PlacementKind::ComputeRoot) {
                all_resolved = false;
                break;
            }
            std::string outer_v;
            std::string inner_v;
            // Pick the host stage that actually reads `pnode` (e.g. stage 1 update of `hist_rows`),
            // falling back to stage 0 when `dc_name` is a nested producer rather than `h_idx` itself.
            size_t host_stage_idx = 0;
            if (dc_name == dag.nodes[h_idx].name) {
                for (const EdgeFootprint &ef : dag.nodes[h_idx].incoming_edges) {
                    if (ef.producer_name == pnode.name && ef.consumer_stage >= 0 &&
                        static_cast<size_t>(ef.consumer_stage) < h_spec.stages.size()) {
                        host_stage_idx = static_cast<size_t>(ef.consumer_stage);
                        break;
                    }
                }
            }
            const StageScheduleSpec &hst0 = h_spec.stages[host_stage_idx];
            for (int k = static_cast<int>(hst0.reorder_vars.size()) - 1; k >= 0; --k) {
                const std::string &vn = hst0.reorder_vars[static_cast<size_t>(k)];
                const LoopAnnotation ann = get_loop_annotation(hst0, vn);
                if ((is_gpu && ann == LoopAnnotation::GPUBlock) ||
                    (!is_gpu && ann == LoopAnnotation::Parallel)) {
                    outer_v = vn;
                    if (!is_gpu && k >= 1 &&
                        get_loop_annotation(hst0, hst0.reorder_vars[static_cast<size_t>(k - 1)]) ==
                            LoopAnnotation::Serial) {
                        inner_v = hst0.reorder_vars[static_cast<size_t>(k - 1)];
                    }
                    break;
                }
            }
            if (outer_v.empty()) {
                all_resolved = false;
                break;
            }
            distinct_hosts.insert(h_idx);
            branches.push_back(BranchTarget{dc_name, h_idx, outer_v, inner_v});
        }
        if (!all_resolved || distinct_hosts.size() < 2) {
            continue;
        }

        // Order branches so the largest-domain or downstream consumer keeps primary `pnode`
        // (allowing sparse inline into `lPyramid[0]` / `interpolated[0]` or scanline fusion),
        // while earlier/decimated consumers (`gPyramid[1]` / `downsampled[1]` / `hist_rows`) get `clone_in`.
        std::stable_sort(branches.begin(), branches.end(), [&](const BranchTarget &a, const BranchTarget &b) {
            return a.host_idx > b.host_idx;
        });

        ScheduleTree cand = base_tree;
        clear_compute_with_links(cand, pnode.name);
        for (size_t ui = 0; ui < cand.funcs.size(); ++ui) {
            FuncScheduleSpec &ufs = cand.funcs[ui];
            if ((ufs.placement == PlacementKind::ComputeAt ||
                 ufs.placement == PlacementKind::StoreAtComputeAt) &&
                (ufs.compute_at_func == pnode.name || ufs.store_at_func == pnode.name)) {
                clear_compute_with_links(cand, dag.nodes[ui].name);
                ufs.placement = PlacementKind::ComputeInline;
                ufs.stages.clear();
            }
        }
        FuncScheduleSpec *fs = cand.find_func(pnode.name);
        if (!fs) {
            continue;
        }

        std::set<std::string> mutated = {pnode.name};
        const int v_lanes = is_gpu ? 1 : natural_vector_lanes(pnode, target, hw);
        for (size_t bi = 1; bi < branches.size(); ++bi) {
            const BranchTarget &br = branches[bi];
            VirtualStageSpec ci;
            ci.kind = VirtualNodeKind::SplitCone;
            ci.consumer_funcs.push_back(br.direct_caller);
            ci.anchor_func = dag.nodes[br.host_idx].name;
            if (!is_gpu && !br.inner_var.empty()) {
                ci.store_at_var = br.outer_var;
                ci.compute_at_var = br.inner_var;
                ci.hoist_storage = true;
            } else {
                ci.compute_at_var = br.outer_var;
                ci.hoist_storage = !is_gpu;
            }
            ci.memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
            ci.vec_lanes = v_lanes;
            ci.bx = 16;
            ci.by = 8;
            fs->virtual_nodes.push_back(std::move(ci));
            mutated.insert(dag.nodes[br.host_idx].name);
        }

        const BranchTarget &prim = branches[0];
        const FuncNode &prim_dc = *dag.find_node(prim.direct_caller);
        bool can_inline_prim = can_inline_func(pnode) && alu_ops <= gtune.max_inlined_ast_ops / 2;
        if (can_inline_prim) {
            int sites_in_dc = 0;
            for (const EdgeFootprint &ef : prim_dc.incoming_edges) {
                if (ef.producer_name == pnode.name) {
                    sites_in_dc += (std::max)(1, ef.call_site_count);
                }
            }
            const double inline_extra_flops =
                static_cast<double>((std::max)(0, sites_in_dc + static_cast<int>(m) - 2)) *
                static_cast<double>((std::max)(int64_t{1}, alu_ops));
            if (inline_extra_flops < rhs_dram) {
                ScheduleTree inline_cand = cand;
                if (FuncScheduleSpec *ifs = inline_cand.find_func(pnode.name)) {
                    ifs->placement = PlacementKind::ComputeInline;
                    ifs->stages.clear();
                    ifs->est_roofline_ns *= 0.1;
                    out.push_back(ProposedNeighbor{
                        std::move(inline_cand), dag.nodes[prim.host_idx].subgraph_id, mutated, 0.0, "CloneSoftCutInline"});
                }
            }
        }

        // Anchor primary `pnode` at `prim_dc`'s inner compute loop when `prim_dc` is already
        // fused inside `prim.host_idx` so `pnode`'s working set stays in L1/L2 cache.
        const FuncScheduleSpec &prim_dc_spec = base_tree.funcs[prim_dc.topo_index];
        const bool prim_dc_fused_in_host =
            ((prim_dc_spec.placement == PlacementKind::ComputeAt ||
              prim_dc_spec.placement == PlacementKind::StoreAtComputeAt) &&
             prim_dc_spec.compute_at_func == dag.nodes[prim.host_idx].name &&
             !prim_dc_spec.compute_at_var.empty());
        if (prim_dc_fused_in_host) {
            fs->placement = PlacementKind::ComputeAt;
            fs->compute_at_func = dag.nodes[prim.host_idx].name;
            fs->compute_at_var = prim_dc_spec.compute_at_var;
            fs->store_at_func.clear();
            fs->store_at_var.clear();
            fs->hoist_storage = !is_gpu;
            fs->memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
        } else if (!is_gpu && !prim.inner_var.empty()) {
            fs->placement = PlacementKind::StoreAtComputeAt;
            fs->store_at_func = dag.nodes[prim.host_idx].name;
            fs->store_at_var = prim.outer_var;
            fs->compute_at_func = dag.nodes[prim.host_idx].name;
            fs->compute_at_var = prim.inner_var;
            fs->hoist_storage = true;
            fs->memory_type = MemoryType::Auto;
        } else {
            fs->placement = PlacementKind::ComputeAt;
            fs->compute_at_func = dag.nodes[prim.host_idx].name;
            fs->compute_at_var = prim.outer_var;
            fs->hoist_storage = !is_gpu;
            fs->memory_type = is_gpu ? MemoryType::GPUShared : MemoryType::Auto;
        }
        // Rebuild `fs->stages[0]` as a clean inner vectorized/GPUThread stage without root Parallel/tile splits.
        const std::vector<std::string> p_vars = get_pure_storage_args(pnode);
        if (!p_vars.empty()) {
            StageScheduleSpec clean_st;
            clean_st.stage_index = 0;
            clean_st.reorder_vars = p_vars;
            if (!is_gpu && v_lanes > 1) {
                SplitDirective vsp;
                vsp.old_var = p_vars[0];
                vsp.outer_var = "pg_vxo";
                vsp.inner_var = "pg_vxi";
                vsp.factor = v_lanes;
                vsp.tail = TailStrategy::GuardWithIf;
                clean_st.splits.push_back(vsp);
                clean_st.reorder_vars[0] = "pg_vxo";
                clean_st.reorder_vars.insert(clean_st.reorder_vars.begin(), "pg_vxi");
                set_loop_annotation(clean_st, "pg_vxi", LoopAnnotation::Vectorize);
            } else if (is_gpu) {
                for (size_t d = 0; d < (std::min)(size_t{2}, p_vars.size()); ++d) {
                    set_loop_annotation(clean_st, p_vars[d], LoopAnnotation::GPUThread);
                }
            }
            fs->stages = {std::move(clean_st)};
            fs->tile_x = v_lanes;
            fs->tile_y = 1;
            fs->unroll_factor = 1;
        }
        fs->est_roofline_ns *= 0.25;
        mutated.insert(dag.nodes[prim.host_idx].name);
        out.push_back(ProposedNeighbor{
            std::move(cand), dag.nodes[prim.host_idx].subgraph_id, std::move(mutated), 0.0, "CloneSoftCut"});
    }
}

// Law 3 & Law 4 (`ToggleNeverPartition` & `InjectPrefetch` Rewrite Operators):
// Proposes `.never_partition_all()` on bottleneck stages with clamped/stencil boundary splitting
// and non-faulting CPU `.prefetch()` on streaming loops reading materialized `ComputeRoot` producers.
void propose_never_partition_and_prefetch_rewrites(const ScheduleTree &base_tree,
                                                   const FuncGraphInfo &dag,
                                                   const TraceReport &trace,
                                                   const FuncNode &node,
                                                   const Target &target,
                                                   const HardwareProfile &hw,
                                                   std::vector<ProposedNeighbor> &out) {
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement == PlacementKind::ComputeInline || orig->stages.empty()) {
        return;
    }

    if (!orig->never_partition_all && !orig->has_lock(ScheduleLock::Stages)) {
        bool has_clamp_or_stencil = node.has_boundary_clamp_select || node.pyramid_octave >= 1;
        for (const EdgeFootprint &ef : node.incoming_edges) {
            if (!ef.is_pointwise || ef.is_downsample || ef.is_upsample) {
                has_clamp_or_stencil = true;
                break;
            }
        }
        if (has_clamp_or_stencil) {
            ScheduleTree cand = base_tree;
            if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                fs->never_partition_all = true;
                out.push_back(ProposedNeighbor{
                    std::move(cand), node.subgraph_id, {node.name}, 0.0, "ToggleNeverPartition"});
            }
        }
    }

    if (!target.has_gpu_feature() && orig->placement == PlacementKind::ComputeRoot &&
        !orig->has_lock(ScheduleLock::Stages) && orig->stages[0].prefetches.empty()) {
        SimulatedStage sim = simulate_stage_loops(node, &trace, orig->stages[0]);
        std::string scan_var;
        if (sim.valid && sim.inner_to_outer.size() >= 2) {
            for (const SimulatedLoop &sl : sim.inner_to_outer) {
                if (!sl.is_rvar && sl.annotation == LoopAnnotation::Serial && sl.total_extent_est >= 4) {
                    scan_var = sl.var;
                    break;
                }
            }
        }
        const uint64_t l1_bytes = hw.cache_hierarchy.l1d_bytes_per_core > 0 ?
                                      hw.cache_hierarchy.l1d_bytes_per_core :
                                      32768ULL;
        if (!scan_var.empty()) {
            for (const std::string &pname : node.producers) {
                const FuncNode *pn = dag.find_node(pname);
                const FuncScheduleSpec *ps = pn ? base_tree.find_func(pn->name) : nullptr;
                if (!pn || !ps || is_extern_func(*pn) || ps->placement != PlacementKind::ComputeRoot ||
                    static_cast<uint64_t>((std::max)(int64_t{0}, pn->estimated_root_bytes)) < l1_bytes) {
                    continue;
                }
                ScheduleTree cand = base_tree;
                if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
                    fs->stages[0].prefetches.push_back(PrefetchSpec{pn->name, scan_var, scan_var, 2});
                    out.push_back(ProposedNeighbor{
                        std::move(cand), node.subgraph_id, {node.name}, 0.0, "InjectPrefetch"});
                }
                break;
            }
        }
    }
}

// Law 5 (`FuseSiblings` Rewrite Operator): Proposes horizontal `compute_with` sibling loop fusion
// across each subgraph on `base_tree`.
void propose_sibling_compute_with_rewrites(const ScheduleTree &base_tree,
                                           const FuncGraphInfo &dag,
                                           const TraceReport &trace,
                                           std::vector<ProposedNeighbor> &out) {
    for (const Subgraph &sg : dag.subgraphs) {
        ScheduleTree cand = base_tree;
        try_apply_sibling_compute_with(cand, dag, &trace, sg);
        if (cand.structural_hash() == base_tree.structural_hash()) {
            continue;
        }
        std::set<std::string> mutated;
        for (size_t i = 0; i < cand.funcs.size(); ++i) {
            if (cand.funcs[i].compute_with_func != base_tree.funcs[i].compute_with_func) {
                mutated.insert(cand.funcs[i].func_name);
            }
        }
        if (!mutated.empty()) {
            out.push_back(ProposedNeighbor{std::move(cand), sg.id, std::move(mutated), 0.0, "FuseSiblings"});
        }
    }
}

// Law 5 (`AlignStorage` Rewrite Operator): Aligns a `ComputeRoot` bottleneck producer's stride-1
// `storage_order[0]` with its dominant consumer's preferred reuse / stride-1 lane dimension.
void propose_cross_cut_storage_order_rewrites(const ScheduleTree &base_tree,
                                              const FuncGraphInfo &dag,
                                              const FuncNode &node,
                                              std::vector<ProposedNeighbor> &out) {
    if (node.is_output || node.is_extern || node.root_bounds.size() < 2 || node.consumers.empty()) {
        return;
    }
    const FuncScheduleSpec *orig = base_tree.find_func(node.name);
    if (!orig || orig->placement != PlacementKind::ComputeRoot || orig->has_lock(ScheduleLock::Storage)) {
        return;
    }
    const std::vector<std::string> p_args = get_pure_storage_args(node);
    if (p_args.size() < 2) {
        return;
    }
    for (const std::string &cname : node.consumers) {
        const FuncNode *cn = dag.find_node(cname);
        if (!cn || cn->preferred_reuse_lane_dim < 1 ||
            static_cast<size_t>(cn->preferred_reuse_lane_dim) >= p_args.size()) {
            continue;
        }
        const int target_dim = cn->preferred_reuse_lane_dim;
        std::vector<std::string> new_order;
        new_order.reserve(p_args.size());
        new_order.push_back(p_args[static_cast<size_t>(target_dim)]);
        for (size_t d = 0; d < p_args.size(); ++d) {
            if (static_cast<int>(d) != target_dim) {
                new_order.push_back(p_args[d]);
            }
        }
        if (orig->storage_order == new_order) {
            continue;
        }
        ScheduleTree cand = base_tree;
        if (FuncScheduleSpec *fs = cand.find_func(node.name)) {
            fs->storage_order = std::move(new_order);
            fs->align_dim_var = fs->storage_order[0];
            out.push_back(ProposedNeighbor{std::move(cand), node.subgraph_id, {node.name}, 0.0, "AlignStorage"});
        }
        break;
    }
}

// Law 5 (`Crossover` Rewrite Operator): Recombines non-conflicting `ComputeRoot` stage/storage
// schedules from the runner-up measured candidate in `timed_candidates` onto `best_tree`.
void propose_pareto_schedule_crossover(const ScheduleTree &best_tree,
                                       const FuncGraphInfo &dag,
                                       const std::vector<TimedCandidate> &timed_candidates,
                                       std::vector<ProposedNeighbor> &out) {
    if (timed_candidates.size() < 2) {
        return;
    }
    const uint64_t best_h = best_tree.structural_hash();
    const ScheduleTree *runner_up = nullptr;
    double best_alt_ns = std::numeric_limits<double>::infinity();
    for (const TimedCandidate &tc : timed_candidates) {
        if (tc.wall_time_ns > 0.0 && tc.wall_time_ns < best_alt_ns &&
            tc.tree.structural_hash() != best_h &&
            tc.tree.funcs.size() == best_tree.funcs.size()) {
            best_alt_ns = tc.wall_time_ns;
            runner_up = &tc.tree;
        }
    }
    if (!runner_up) {
        return;
    }

    ScheduleTree crossed = best_tree;
    std::set<std::string> mutated;
    int target_sg = 0;
    for (size_t i = 0; i < dag.nodes.size(); ++i) {
        const FuncScheduleSpec &fa = best_tree.funcs[i];
        const FuncScheduleSpec &fb = runner_up->funcs[i];
        if (fa.has_lock(ScheduleLock::Stages) || fa.placement != PlacementKind::ComputeRoot ||
            fb.placement != PlacementKind::ComputeRoot ||
            has_upstream_attached_producers(best_tree, dag.nodes[i].name) ||
            has_upstream_attached_producers(*runner_up, dag.nodes[i].name)) {
            continue;
        }
        if (fa.tile_x != fb.tile_x || fa.tile_y != fb.tile_y ||
            fa.unroll_factor != fb.unroll_factor || fa.gpu_max_registers != fb.gpu_max_registers) {
            crossed.funcs[i] = fb;
            mutated.insert(dag.nodes[i].name);
            target_sg = dag.nodes[i].subgraph_id;
        }
    }
    if (!mutated.empty()) {
        out.push_back(ProposedNeighbor{std::move(crossed), target_sg, std::move(mutated), 0.0, "Crossover"});
    }
}

// Generates counter-guided & CEGAR neighbor mutations across `bottleneck_indices` (honoring
// per-Func `ScheduleLock` bits), analytically prunes infeasible trees, deduplicates against
// `evaluated_hashes` and `best_tree`, and sorts feasible neighbors by surrogate predicted runtime.
std::vector<ProposedNeighbor> build_ranked_coordinate_descent_neighbors(
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
    const SurrogateModel &surrogate,
    const ScheduleTree &best_tree,
    const ScheduleTree &baseline_tree,
    const std::map<std::string, FuncProfileMetrics> &best_metrics,
    const std::vector<int> &bottleneck_indices,
    const std::vector<TimedCandidate> &timed_candidates,
    const std::set<uint64_t> &evaluated_hashes) {
    const SearchTuningConfig &stune = options.tuning.search;
    std::vector<ProposedNeighbor> raw_neighbors;

    propose_sibling_compute_with_rewrites(best_tree, dag, trace, raw_neighbors);
    propose_pareto_schedule_crossover(best_tree, dag, timed_candidates, raw_neighbors);

    // Module 5 (`GuardSynthesizer`): Synthesize conjunctive runtime `.specialize()` fast-path guards
    // on the tournament-winning schedule (avoiding 2x IR bloat across Phase 3 screening candidates).
    {
        ScheduleTree guarded_cand = best_tree;
        synthesize_fast_path_guards(guarded_cand, dag, target, hw, options.tuning.grammar);
        if (guarded_cand.structural_hash() != best_tree.structural_hash()) {
            std::set<std::string> g_mut;
            int g_sg = 0;
            for (size_t i = 0; i < dag.nodes.size() && i < guarded_cand.funcs.size(); ++i) {
                if (!guarded_cand.funcs[i].param_guards.empty()) {
                    g_mut.insert(dag.nodes[i].name);
                    g_sg = dag.nodes[i].subgraph_id;
                }
            }
            if (!g_mut.empty()) {
                raw_neighbors.push_back(ProposedNeighbor{
                    std::move(guarded_cand), g_sg, std::move(g_mut), 0.0, "SynthesizeGuards"});
            }
        }
    }

    for (size_t bi = 0; bi < bottleneck_indices.size(); ++bi) {
        const FuncNode &node = dag.nodes[bottleneck_indices[bi]];
        FuncProfileMetrics metrics;
        auto mit = best_metrics.find(node.name);
        if (mit != best_metrics.end()) {
            metrics = mit->second;
        }

        aslog(2) << "ProfileGuided [Phase 4]: bottleneck #" << (bi + 1) << " '" << node.name
                 << "' (time=" << ((metrics.time_ns + metrics.device_copy_time_ns) * 1e-6) << " ms)\n";

        const FuncScheduleSpec *cur_spec = best_tree.find_func(node.name);
        const bool lock_placement = cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::Placement);
        const bool lock_stages = cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::Stages);
        const bool lock_splits = cur_spec != nullptr && cur_spec->has_lock(ScheduleLock::SplitFactors);

        if (!lock_stages) {
            propose_gather_scatter_neighbors(best_tree, node, metrics, hw, raw_neighbors);
            const double alu_per_byte = estimate_func_alu_per_byte(node, metrics);
            propose_cegar_utilization_repairs(best_tree, node, metrics, target, hw, stune, raw_neighbors);
            propose_cegar_vector_register_repairs(best_tree, node, metrics, target, hw, stune, alu_per_byte, raw_neighbors);
            propose_cegar_locality_repairs(best_tree, node, metrics, target, hw, stune, alu_per_byte, raw_neighbors);
        }
        if (!lock_placement) {
            propose_placement_and_rdom_neighbors(best_tree, baseline_tree, dag, node, metrics, target, stune, raw_neighbors);
            propose_soft_cut_clone_in_rewrites(
                best_tree, dag, node, target, hw, options.tuning.grammar, raw_neighbors);
        }
        propose_never_partition_and_prefetch_rewrites(
            best_tree, dag, trace, node, target, hw, raw_neighbors);
        propose_cross_cut_storage_order_rewrites(best_tree, dag, node, raw_neighbors);
        if (!lock_splits) {
            propose_tile_and_unroll_neighbors(best_tree, node, target, hw, raw_neighbors);
        }
        // Extension 4: CUDA `.gpu_max_registers(DeviceAPI::CUDA, cap)` occupancy sweep on the
        // enclosing `ComputeRoot` kernel host (`node` if `ComputeRoot`, else its `compute_at` root).
        if (bi == 0 && target.has_feature(Target::CUDA) &&
            !options.tuning.grammar.gpu_max_registers_candidates.empty()) {
            int root_k_idx = node.topo_index;
            if (cur_spec != nullptr && cur_spec->placement != PlacementKind::ComputeRoot &&
                !cur_spec->compute_at_func.empty()) {
                if (const FuncNode *rn = dag.find_node(cur_spec->compute_at_func)) {
                    root_k_idx = rn->topo_index;
                }
            }
            if (root_k_idx >= 0 && root_k_idx < static_cast<int>(best_tree.funcs.size()) &&
                best_tree.funcs[root_k_idx].placement == PlacementKind::ComputeRoot &&
                !best_tree.funcs[root_k_idx].has_lock(ScheduleLock::Storage)) {
                for (int cap : options.tuning.grammar.gpu_max_registers_candidates) {
                    if (cap <= 0 || best_tree.funcs[root_k_idx].gpu_max_registers == cap) {
                        continue;
                    }
                    ScheduleTree reg_cand = best_tree;
                    reg_cand.funcs[root_k_idx].gpu_max_registers = cap;
                    raw_neighbors.push_back(ProposedNeighbor{
                        std::move(reg_cand),
                        dag.nodes[root_k_idx].subgraph_id,
                        {dag.nodes[root_k_idx].name},
                        0.0,
                        "MaxRegisters"});
                }
            }
        }
    }

    const int num_subgraphs = (std::max)(1, static_cast<int>(dag.subgraphs.size()));
    std::vector<ProposedNeighbor> feasible_neighbors;
    std::set<uint64_t> neighbor_hashes = evaluated_hashes;
    neighbor_hashes.insert(best_tree.structural_hash());

    for (ProposedNeighbor &prop : raw_neighbors) {
        const int sg_id = std::clamp(prop.subgraph_id, 0, num_subgraphs - 1);
        apply_hardware_binding_and_legality(
            prop.tree, dag, &trace, target, hw, options.tuning.grammar);
        PruneDecision pd = evaluate_and_prune_subgraph(
            prop.tree, dag, trace, sg_id, target, hw, options.memory_limit_bytes, options.tuning);
        if (!pd.feasible) {
            continue;
        }
        if (!neighbor_hashes.insert(prop.tree.structural_hash()).second) {
            continue;
        }
        prop.predicted_ns = predict_tree_ns(surrogate, prop, dag, best_metrics, hw);
        feasible_neighbors.push_back(std::move(prop));
    }

    std::stable_sort(feasible_neighbors.begin(), feasible_neighbors.end(),
                     [](const ProposedNeighbor &a, const ProposedNeighbor &b) {
                         return a.predicted_ns < b.predicted_ns;
                     });
    return feasible_neighbors;
}

// One Phase 4 round: fits `surrogate`, proposes and surrogate-ranks CEGAR/neighborhood schedules around
// the top bottleneck stages of `best_tree`, benchmarks the `nnls_max_neighbors` best-ranked ones not
// yet in `evaluated_hashes`, and updates `best_tree` / `best_wall_ns` on improvement.
// Returns how many neighbors were actually measured (0 when none remain or the budget is spent).
int run_nnls_coordinate_descent(const Pipeline &pipeline,
                                const FuncGraphInfo &dag,
                                const TraceReport &trace,
                                const Target &target,
                                const HardwareProfile &hw,
                                const Options &options,
                                BudgetTimer &timer,
                                SurrogateModel &surrogate,
                                const ScheduleTree &baseline_tree,
                                const std::map<std::string, FuncProfileMetrics> &best_metrics,
                                ScheduleTree &best_tree,
                                double &best_wall_ns,
                                std::vector<TimedCandidate> &timed_candidates,
                                std::set<uint64_t> &evaluated_hashes,
                                int &total_evals,
                                int round,
                                double reserve_sec,
                                DecisionLog *dlog = nullptr) {
    const SearchTuningConfig &stune = options.tuning.search;
    surrogate.fit(stune.nnls_ridge_lambda, stune.surrogate_mode);

    const std::vector<int> bottleneck_indices = rank_bottleneck_func_indices(
        dag, best_tree, best_metrics, stune.nnls_top_bottlenecks);
    if (dlog != nullptr) {
        double total_prof_ns = 0.0;
        for (const auto &kv : best_metrics) {
            total_prof_ns += kv.second.time_ns + kv.second.device_copy_time_ns;
        }
        for (int bidx : bottleneck_indices) {
            const FuncNode &bn = dag.nodes[static_cast<size_t>(bidx)];
            const FuncScheduleSpec *bs = best_tree.find_func(bn.name);
            double p_ns = 0.0;
            if (auto mit = best_metrics.find(bn.name); mit != best_metrics.end()) {
                p_ns = mit->second.time_ns + mit->second.device_copy_time_ns;
            }
            const char *pl_str = "ComputeRoot";
            if (bs != nullptr) {
                switch (bs->placement) {
                case PlacementKind::ComputeInline:
                    pl_str = "ComputeInline";
                    break;
                case PlacementKind::ComputeRoot:
                    pl_str = "ComputeRoot";
                    break;
                case PlacementKind::ComputeAt:
                    pl_str = "ComputeAt";
                    break;
                case PlacementKind::StoreAtComputeAt:
                    pl_str = "StoreAtComputeAt";
                    break;
                }
            }
            dlog->bottlenecks.push_back(BottleneckFuncEntry{
                bn.name,
                bn.subgraph_id,
                pl_str,
                p_ns * 1e-6,
                total_prof_ns > 0.0 ? (100.0 * p_ns / total_prof_ns) : 0.0,
                bs != nullptr ? (bs->est_roofline_ns * 1e-6) : 0.0});
        }
    }

    if (timer.expired(1.5 + reserve_sec)) {
        aslog(1) << "ProfileGuided [Phase 4]: skipping hardware coordinate descent (remaining budget "
                 << timer.remaining_sec() << "s).\n";
        return 0;
    }

    std::vector<ProposedNeighbor> feasible_neighbors = build_ranked_coordinate_descent_neighbors(
        dag, trace, target, hw, options, surrogate, best_tree, baseline_tree,
        best_metrics, bottleneck_indices, timed_candidates, evaluated_hashes);

    aslog(1) << "ProfileGuided [Phase 4]: evaluating up to " << feasible_neighbors.size()
             << " counter-guided neighbors ranked by NNLS (" << surrogate.num_observations()
             << " observations).\n";

    const size_t max_cd_evals = (std::min)(static_cast<size_t>((std::max)(1, stune.nnls_max_neighbors)), feasible_neighbors.size());
    if (max_cd_evals == 0 || timer.expired(1.0 + reserve_sec)) {
        if (dlog != nullptr) {
            for (const ProposedNeighbor &pn : feasible_neighbors) {
                dlog->rewrites.push_back(RewriteProposalEntry{
                    pn.operator_name,
                    std::vector<std::string>(pn.mutated_funcs.begin(), pn.mutated_funcs.end()),
                    pn.predicted_ns * 1e-6,
                    false,
                    -1.0,
                    false,
                    "skipped_budget"});
            }
        }
        return 0;
    }

    std::vector<ScheduleTree> cd_batch;
    cd_batch.reserve(max_cd_evals);
    for (size_t idx = 0; idx < max_cd_evals; ++idx) {
        cd_batch.push_back(feasible_neighbors[idx].tree);
        evaluated_hashes.insert(feasible_neighbors[idx].tree.structural_hash());
    }

    const double cd_budget = (std::max)(1.5, timer.remaining_sec() - 0.8 - reserve_sec);
    const double t_cd0 = timer.elapsed_sec();
    std::vector<CandidateRunResult> cd_results = evaluate_candidates_batch(
        pipeline, cd_batch, dag, target, hw, options,
        /*collect_profile_counters=*/false, cd_budget);
    record_batch_eval_summary(
        dlog, "phase4_round" + std::to_string(round), static_cast<int>(cd_batch.size()),
        cd_budget, timer.elapsed_sec() - t_cd0, cd_results);

    int measured = 0;
    for (size_t idx = 0; idx < feasible_neighbors.size(); ++idx) {
        const ProposedNeighbor &pn = feasible_neighbors[idx];
        if (idx >= cd_results.size()) {
            break;  // ranked below this round's cut; later rounds may still measure it
        }
        const CandidateRunResult &res = cd_results[idx];
        if (res.timed_out && res.error_message == "Batch budget expired") {
            if (dlog != nullptr) {
                dlog->rewrites.push_back(RewriteProposalEntry{
                    pn.operator_name,
                    std::vector<std::string>(pn.mutated_funcs.begin(), pn.mutated_funcs.end()),
                    pn.predicted_ns * 1e-6,
                    false,
                    -1.0,
                    false,
                    "batch_budget_expired"});
            }
            continue;
        }
        ++total_evals;
        ++measured;
        if (!res.succeeded || res.wall_time_ns <= 0.0) {
            if (dlog != nullptr) {
                dlog->rewrites.push_back(RewriteProposalEntry{
                    pn.operator_name,
                    std::vector<std::string>(pn.mutated_funcs.begin(), pn.mutated_funcs.end()),
                    pn.predicted_ns * 1e-6,
                    true,
                    -1.0,
                    false,
                    res.timed_out ? "timed_out" : "failed"});
            }
            continue;
        }
        timed_candidates.push_back(TimedCandidate{cd_batch[idx], res.wall_time_ns});
        const bool improved = (res.wall_time_ns < best_wall_ns);
        if (improved) {
            aslog(1) << "ProfileGuided [Phase 4]: neighbor (" << pn.operator_name << ") improved wall_time "
                     << (best_wall_ns * 1e-6) << " ms -> " << (res.wall_time_ns * 1e-6) << " ms.\n";
            best_wall_ns = res.wall_time_ns;
            best_tree = cd_batch[idx];
        }
        if (dlog != nullptr) {
            dlog->rewrites.push_back(RewriteProposalEntry{
                pn.operator_name,
                std::vector<std::string>(pn.mutated_funcs.begin(), pn.mutated_funcs.end()),
                pn.predicted_ns * 1e-6,
                true,
                res.wall_time_ns * 1e-6,
                improved,
                improved ? "accepted" : "slower"});
        }
    }
    return measured;
}

// -----------------------------------------------------------------------------
// Phase 5: Winner Verification & Summary Formatting
// -----------------------------------------------------------------------------

// Verifies numerical equivalence of `best_tree`, falling back through up to 5 fastest
// distinct runner-up schedules in `timed_candidates` and finally `baseline_tree` if needed.
ScheduleTree select_verified_winner(const Pipeline &pipeline,
                                    const ScheduleTree &best_tree,
                                    double &best_wall_ns,
                                    const ScheduleTree &baseline_tree,
                                    double baseline_wall_ns,
                                    std::vector<TimedCandidate> &timed_candidates,
                                    const FuncGraphInfo &dag,
                                    const Target &target,
                                    const Options &options,
                                    BudgetTimer &timer,
                                    EquivalenceResult &eq_out) {
    eq_out = verify_numerical_equivalence(pipeline, best_tree, dag, target, options);
    if (eq_out.equivalent) {
        aslog(1) << "ProfileGuided [Phase 5]: numerical equivalence verified (max_abs_err="
                 << eq_out.max_abs_err << ", max_rel_err=" << eq_out.max_rel_err << ").\n";
        return best_tree;
    }

    aslog(1) << "ProfileGuided [Phase 5]: primary winner failed equivalence ("
             << eq_out.mismatch_detail << "); checking runner-up schedules.\n";

    std::stable_sort(timed_candidates.begin(), timed_candidates.end(),
                     [](const TimedCandidate &a, const TimedCandidate &b) {
                         return a.wall_time_ns < b.wall_time_ns;
                     });

    std::set<uint64_t> tried = {best_tree.structural_hash()};
    int checked = 0;
    for (const TimedCandidate &cand : timed_candidates) {
        if (checked >= 5 || timer.expired(0.2)) {
            break;
        }
        if (!tried.insert(cand.tree.structural_hash()).second) {
            continue;
        }
        ++checked;
        EquivalenceResult cand_eq = verify_numerical_equivalence(pipeline, cand.tree, dag, target, options);
        if (cand_eq.equivalent) {
            aslog(1) << "ProfileGuided [Phase 5]: runner-up schedule passed equivalence (wall_time="
                     << (cand.wall_time_ns * 1e-6) << " ms).\n";
            best_wall_ns = cand.wall_time_ns;
            eq_out = std::move(cand_eq);
            return cand.tree;
        }
    }

    const std::string primary_fail = eq_out.mismatch_detail;
    aslog(1) << "ProfileGuided [Phase 5]: falling back to conservative baseline schedule.\n";
    best_wall_ns = baseline_wall_ns;
    eq_out = verify_numerical_equivalence(pipeline, baseline_tree, dag, target, options);
    if (eq_out.equivalent && !primary_fail.empty()) {
        eq_out.mismatch_detail = "baseline_fallback_after_equiv_fail: " + primary_fail;
    }
    return baseline_tree;
}

// Formats the single-line `// PGAS Summary: ...` header comment emitted into generated C++ schedules.
std::string format_summary_comment(double best_wall_ns,
                                   double baseline_wall_ns,
                                   int num_subgraphs,
                                   int total_evals,
                                   const EquivalenceResult &eq) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3);
    oss << "// PGAS Summary: ";
    if (std::isfinite(best_wall_ns) && best_wall_ns > 0.0) {
        oss << "wall_time=" << (best_wall_ns * 1e-6) << " ms";
        if (std::isfinite(baseline_wall_ns) && baseline_wall_ns > 0.0) {
            oss << std::setprecision(2)
                << " (speedup vs baseline: " << (baseline_wall_ns / best_wall_ns) << "x)";
        }
    } else {
        oss << "mode=budget_fallback";
    }
    oss << ", subgraphs=" << num_subgraphs
        << ", candidates_evaluated=" << total_evals
        << ", verified=" << (eq.equivalent ? "true" : "false");
    return oss.str();
}

// Executes the measurement-driven Group-and-Measure Phase 3 (`search.engine = "groups"`):
//   1. Isolated un-profiled timing of per-subgraph candidate pools (or whole-pipeline screening
//      when `num_subgraphs == 1`), grafted alongside an `all_root` + `RecomputeOrStore` seed,
//   2. Iterative pairwise group merging, per-edge gather `SplitCone` (`clone_in`), and 4D `(z, c)`
//      slice-pyramid hoisting (`generate_group_structural_candidates`),
//   3. Isolated per-group bottleneck attribution (`measure_group_profile_metrics`) for Phase 4.
FinalistSelectionResult run_groups_engine_phase3(
    const Pipeline &pipeline,
    const FuncGraphInfo &dag,
    const TraceReport &trace,
    const std::vector<Subgraph> &subgraphs,
    const std::vector<std::vector<ScheduleTree>> &subgraph_pools,
    const ScheduleTree &baseline,
    ScheduleMode eff_mode,
    double seed_wall_ns,
    const ScheduleTree *seed_ptr,
    const Target &target,
    const HardwareProfile &hw,
    const Options &options,
    BudgetTimer &timer,
    int &total_evals,
    std::map<std::string, FuncProfileMetrics> &best_profile_metrics,
    SurrogateModel &surrogate,
    DecisionLog *dlog) {
    FinalistSelectionResult out;
    const int num_subgraphs = static_cast<int>(subgraphs.size());
    const bool has_refined_seed_time =
        (eff_mode == ScheduleMode::Refine && std::isfinite(seed_wall_ns));
    out.best_tree = baseline;
    out.best_wall_ns = has_refined_seed_time ?
                           seed_wall_ns :
                           std::numeric_limits<double>::infinity();
    out.baseline_wall_ns = seed_wall_ns;
    if (has_refined_seed_time) {
        out.timed_candidates.push_back(TimedCandidate{baseline, seed_wall_ns});
        out.evaluated_hashes.insert(baseline.structural_hash());
    }

    auto record_whole_batch = [&](const std::vector<ScheduleTree> &batch,
                                  const std::vector<CandidateRunResult> &results) -> bool {
        bool improved = false;
        const uint64_t base_h = baseline.structural_hash();
        for (size_t i = 0; i < batch.size() && i < results.size(); ++i) {
            const CandidateRunResult &r = results[i];
            if (r.timed_out && r.error_message == "Batch budget expired") {
                continue;
            }
            ++total_evals;
            if (!r.succeeded || r.wall_time_ns <= 0.0 || !std::isfinite(r.wall_time_ns)) {
                continue;
            }
            record_surrogate_observations(surrogate, batch[i], dag, r, hw);
            out.timed_candidates.push_back(TimedCandidate{batch[i], r.wall_time_ns});
            if (batch[i].structural_hash() == base_h && !std::isfinite(out.baseline_wall_ns)) {
                out.baseline_wall_ns = r.wall_time_ns;
            }
            if (r.wall_time_ns < out.best_wall_ns) {
                out.best_wall_ns = r.wall_time_ns;
                out.best_tree = batch[i];
                improved = true;
            }
        }
        return improved;
    };

    const double phase4_reserve =
        (std::min)(options.budget_sec * 0.35, (std::max)(3.5, options.budget_sec * 0.25));

    // Step 3G-a: Isolated per-subgraph candidate measurement + grafted finalists.
    const double t_g0 = timer.elapsed_sec();
    if (num_subgraphs <= 1) {
        std::vector<ScheduleTree> batch;
        if (!subgraph_pools.empty()) {
            const size_t cap =
                (std::min)(static_cast<size_t>((std::max)(4, options.num_candidates)),
                           subgraph_pools[0].size());
            for (size_t i = 0; i < cap; ++i) {
                if (out.evaluated_hashes.insert(subgraph_pools[0][i].structural_hash()).second) {
                    batch.push_back(subgraph_pools[0][i]);
                }
            }
        }
        if (out.evaluated_hashes.insert(baseline.structural_hash()).second) {
            batch.push_back(baseline);
        }
        if (!batch.empty() && !timer.expired(phase4_reserve)) {
            const double b_sec = (std::max)(1.5, (timer.remaining_sec() - phase4_reserve) * 0.65);
            const double t0 = timer.elapsed_sec();
            const std::vector<CandidateRunResult> res = evaluate_candidates_batch(
                pipeline, batch, dag, target, hw, options,
                /*collect_profile_counters=*/false, b_sec);
            record_batch_eval_summary(
                dlog, "groups_single_screen", static_cast<int>(batch.size()),
                b_sec, timer.elapsed_sec() - t0, res);
            record_whole_batch(batch, res);
        }
    } else {
        std::vector<ScheduleTree> top1_per_sg(static_cast<size_t>(num_subgraphs));
        std::vector<ScheduleTree> top2_per_sg(static_cast<size_t>(num_subgraphs));
        for (int s = 0; s < num_subgraphs; ++s) {
            top1_per_sg[static_cast<size_t>(s)] = subgraph_pools[static_cast<size_t>(s)][0];
            top2_per_sg[static_cast<size_t>(s)] =
                subgraph_pools[static_cast<size_t>(s)].size() > 1 ?
                    subgraph_pools[static_cast<size_t>(s)][1] :
                    subgraph_pools[static_cast<size_t>(s)][0];
        }

        std::vector<int> sg_order(static_cast<size_t>(num_subgraphs));
        for (int s = 0; s < num_subgraphs; ++s) {
            sg_order[static_cast<size_t>(s)] = s;
        }
        auto sg_pts = [&](int s) -> int64_t {
            int64_t pts = 0;
            for (int fidx : subgraphs[static_cast<size_t>(s)].func_indices) {
                if (fidx >= 0 && fidx < static_cast<int>(dag.nodes.size())) {
                    pts += (std::max)(int64_t{0}, dag.nodes[fidx].estimated_root_points);
                }
            }
            return pts;
        };
        std::stable_sort(sg_order.begin(), sg_order.end(),
                         [&](int a, int b) { return sg_pts(a) > sg_pts(b); });

        Options iso_opts = options;
        iso_opts.tuning.search.timing_min_sec =
            (std::min)(0.03, options.tuning.search.timing_min_sec);
        iso_opts.tuning.search.gpu_timing_min_sec =
            (std::min)(0.08, options.tuning.search.gpu_timing_min_sec);
        const double iso_total_budget =
            (std::max)(1.5, (timer.remaining_sec() - phase4_reserve) * 0.45);
        const double iso_deadline = timer.elapsed_sec() + iso_total_budget;

        for (size_t oi = 0; oi < sg_order.size(); ++oi) {
            const int s = sg_order[oi];
            const auto &pool = subgraph_pools[static_cast<size_t>(s)];
            if (pool.size() <= 1 || timer.elapsed_sec() >= iso_deadline - 0.3) {
                continue;
            }
            if (!can_isolate_subgraph(pipeline, dag, pool[0], s, target, hw, iso_opts.tuning)) {
                continue;
            }
            const size_t k_cap = (std::min)(size_t{6}, pool.size());
            std::vector<ScheduleTree> sg_batch(pool.begin(), pool.begin() + static_cast<ptrdiff_t>(k_cap));
            const double rem_iso = (std::max)(0.8, iso_deadline - timer.elapsed_sec());
            const double slice_sec =
                (std::max)(0.8, rem_iso / static_cast<double>(sg_order.size() - oi));
            const double t0 = timer.elapsed_sec();
            const std::vector<CandidateRunResult> sg_res = evaluate_candidates_batch(
                pipeline, sg_batch, dag, target, hw, iso_opts,
                /*collect_profile_counters=*/false, slice_sec,
                /*isolated_subgraph_id=*/s, /*enforce_batch_hard_cap=*/true);
            record_batch_eval_summary(
                dlog, "groups_iso_sg_" + std::to_string(s), static_cast<int>(sg_batch.size()),
                slice_sec, timer.elapsed_sec() - t0, sg_res);

            std::vector<std::pair<double, size_t>> scored;
            for (size_t i = 0; i < sg_res.size(); ++i) {
                if (sg_res[i].timed_out && sg_res[i].error_message == "Batch budget expired") {
                    continue;
                }
                ++total_evals;
                if (sg_res[i].succeeded && sg_res[i].wall_time_ns > 0.0 &&
                    std::isfinite(sg_res[i].wall_time_ns)) {
                    scored.emplace_back(sg_res[i].wall_time_ns, i);
                }
            }
            if (!scored.empty()) {
                std::sort(scored.begin(), scored.end());
                top1_per_sg[static_cast<size_t>(s)] = sg_batch[scored[0].second];
                top2_per_sg[static_cast<size_t>(s)] =
                    scored.size() > 1 ? sg_batch[scored[1].second] : sg_batch[scored[0].second];
            }
        }

        ScheduleTree all_root_recomp =
            generate_baseline_schedule(dag, target, hw, options.tuning, seed_ptr);
        inline_cheaper_to_recompute(all_root_recomp, dag);
        apply_hardware_binding_and_legality(
            all_root_recomp, dag, &trace, target, hw, options.tuning.grammar);

        std::vector<ScheduleTree> seed_composites;
        for (ScheduleTree cand : {graft_or_single(dag, top1_per_sg),
                                  graft_or_single(dag, top2_per_sg),
                                  all_root_recomp,
                                  baseline}) {
            if (out.evaluated_hashes.insert(cand.structural_hash()).second) {
                seed_composites.push_back(std::move(cand));
            }
        }
        // `SelfWrapRoot` (`f.in(consumers)`) privatizes cross-subgraph scatter intermediates and
        // degenerates to plain `ComputeRoot` inside isolated single-subgraph runs; always include
        // one whole-pipeline composite testing `SelfWrapRoot` when present in any subgraph pool.
        std::vector<ScheduleTree> sw_per_sg = top1_per_sg;
        bool any_sw = false;
        for (int s = 0; s < num_subgraphs; ++s) {
            for (const ScheduleTree &sc : subgraph_pools[static_cast<size_t>(s)]) {
                bool has_sw = false;
                for (const FuncScheduleSpec &fs : sc.funcs) {
                    for (const VirtualStageSpec &vn : fs.virtual_nodes) {
                        if (vn.kind == VirtualNodeKind::SelfWrapRoot) {
                            has_sw = true;
                            break;
                        }
                    }
                    if (has_sw) break;
                }
                if (has_sw) {
                    sw_per_sg[static_cast<size_t>(s)] = sc;
                    any_sw = true;
                    break;
                }
            }
        }
        if (any_sw) {
            ScheduleTree sw_comp = graft_or_single(dag, sw_per_sg);
            if (out.evaluated_hashes.insert(sw_comp.structural_hash()).second) {
                seed_composites.push_back(std::move(sw_comp));
            }
        }
        if (!seed_composites.empty() && !timer.expired(1.5)) {
            const double g_sec =
                (std::max)(2.0, (timer.remaining_sec() - (std::min)(phase4_reserve, timer.remaining_sec() * 0.5)) * 0.6);
            const double t0 = timer.elapsed_sec();
            const std::vector<CandidateRunResult> g_res = evaluate_candidates_batch(
                pipeline, seed_composites, dag, target, hw, options,
                /*collect_profile_counters=*/false, g_sec);
            record_batch_eval_summary(
                dlog, "groups_grafted_seeds", static_cast<int>(seed_composites.size()),
                g_sec, timer.elapsed_sec() - t0, g_res);
            record_whole_batch(seed_composites, g_res);
        }
    }
    if (dlog != nullptr) {
        dlog->record_phase("phase3g_isolated_and_seeds", timer.elapsed_sec() - t_g0, timer);
    }

    // Step 3G-b: Iterative group merging + per-edge gather `SplitCone` + `(z, c)` slice hoisting.
    const double t_gm = timer.elapsed_sec();
    int merge_rounds = 0;
    for (int pass = 0; pass < 2 && !timer.expired(phase4_reserve + 1.0); ++pass) {
        std::vector<ScheduleTree> raw_moves = generate_group_structural_candidates(
            dag, &trace, out.best_tree, target, hw, options.tuning);
        std::vector<ScheduleTree> merge_batch;
        for (ScheduleTree &mv : raw_moves) {
            if (merge_batch.size() >= 10) {
                break;
            }
            if (out.evaluated_hashes.insert(mv.structural_hash()).second) {
                merge_batch.push_back(std::move(mv));
            }
        }
        if (merge_batch.empty()) {
            break;
        }
        const double m_sec = (std::max)(1.5, (timer.remaining_sec() - phase4_reserve) * 0.7);
        const double t0 = timer.elapsed_sec();
        const std::vector<CandidateRunResult> m_res = evaluate_candidates_batch(
            pipeline, merge_batch, dag, target, hw, options,
            /*collect_profile_counters=*/false, m_sec);
        record_batch_eval_summary(
            dlog, "groups_merge_round" + std::to_string(pass),
            static_cast<int>(merge_batch.size()), m_sec, timer.elapsed_sec() - t0, m_res);
        ++merge_rounds;
        if (!record_whole_batch(merge_batch, m_res)) {
            break;
        }
    }
    if (dlog != nullptr) {
        dlog->record_phase("phase3g_group_merges", timer.elapsed_sec() - t_gm, timer,
                           "rounds=" + std::to_string(merge_rounds));
    }

    // Step 3G-c: Populate measured per-group bottleneck profile metrics for Phase 4 & explainer.
    measure_group_profile_metrics(
        pipeline, dag, out.best_tree, target, hw, options, timer,
        /*reserve_sec=*/2.5, total_evals, best_profile_metrics, dlog);

    return out;
}

}  // namespace

// -----------------------------------------------------------------------------
// Public API Implementations
// -----------------------------------------------------------------------------

EquivalenceResult verify_numerical_equivalence(const Pipeline &reference_pipeline,
                                               const ScheduleTree &candidate,
                                               const FuncGraphInfo &dag,
                                               const Target &target,
                                               const Options &options) {
    EquivalenceResult result;
    if (!reference_pipeline.defined() || dag.nodes.empty()) {
        return result;
    }

    if (!can_execute_target_locally(target)) {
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
        const double red_scale = std::sqrt((std::max)(1.0, compute_max_reduction_extent(dag)));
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

ScheduleTree run_tournament_and_refinement(const Pipeline &pipeline,
                                           const FuncGraphInfo &dag,
                                           const TraceReport &trace,
                                           const Target &target,
                                           const HardwareProfile &hw,
                                           const Options &options,
                                           BudgetTimer &timer,
                                           std::string *summary_comment_out,
                                           const ScheduleTree *lifted_schedule,
                                           int num_lifted_touched,
                                           int num_nontrivial_funcs,
                                           DecisionLog *decision_log) {
    DecisionLog fallback_log;  // batch statistics (e.g. compile times) are needed even without a report
    if (decision_log == nullptr) {
        decision_log = &fallback_log;
    }
    const ScheduleMode eff_mode = resolve_effective_schedule_mode(
        options, dag, lifted_schedule, num_lifted_touched, num_nontrivial_funcs);
    if (decision_log != nullptr) {
        const char *m_str = "full";
        switch (eff_mode) {
        case ScheduleMode::Auto:
        case ScheduleMode::Full:
            m_str = "full";
            break;
        case ScheduleMode::Partial:
            m_str = "partial";
            break;
        case ScheduleMode::Refine:
            m_str = "refine";
            break;
        case ScheduleMode::Retarget:
            m_str = "retarget";
            break;
        }
        decision_log->schedule_mode = m_str;
    }

    SurrogateModel surrogate(hw);
    int total_evals = 0;
    const double t_seed0 = timer.elapsed_sec();
    PreparedSeedState seed_state = prepare_lifted_seed_and_freeze_cold_stages(
        pipeline, dag, trace, target, hw, options, eff_mode,
        lifted_schedule, num_lifted_touched, timer, surrogate, total_evals);
    if (decision_log != nullptr && eff_mode != ScheduleMode::Full) {
        decision_log->record_phase("phase1_seed_prep", timer.elapsed_sec() - t_seed0, timer);
    }

    if (dag.nodes.empty()) {
        if (decision_log != nullptr) {
            decision_log->outcome_mode = "empty_pipeline";
        }
        if (summary_comment_out != nullptr) {
            *summary_comment_out = "// PGAS Summary: empty pipeline";
        }
        return seed_state.baseline;
    }

    const ScheduleTree *seed_ptr = seed_state.working_seed.has_value() ? &(*seed_state.working_seed) : nullptr;
    const std::vector<Subgraph> subgraphs = build_effective_subgraphs(dag);
    const int num_subgraphs = static_cast<int>(subgraphs.size());

    // Phase 2: Algebraic Spanning Grammar enumeration & analytical CSP pruning.
    const double t_p2 = timer.elapsed_sec();
    std::vector<std::vector<ScheduleTree>> subgraph_pools = build_subgraph_candidate_pools(
        dag, trace, target, hw, options, seed_state.baseline, num_subgraphs, seed_ptr, decision_log);
    if (decision_log != nullptr) {
        decision_log->record_phase("phase2_grammar_and_prune", timer.elapsed_sec() - t_p2, timer);
    }

    if (!can_execute_target_locally(target) && options.exec_hook.empty()) {
        std::vector<ScheduleTree> rank0_per_sg(static_cast<size_t>(num_subgraphs));
        for (int s = 0; s < num_subgraphs; ++s) {
            rank0_per_sg[static_cast<size_t>(s)] = subgraph_pools[static_cast<size_t>(s)][0];
        }
        ScheduleTree roofline_winner = graft_or_single(dag, rank0_per_sg);
        const double est_ms = estimate_total_roofline_ns(roofline_winner) * 1e-6;
        if (decision_log != nullptr) {
            decision_log->outcome_mode = "analytical_roofline";
            decision_log->equivalence_verified = true;
            decision_log->equivalence_note = "cross_target_analytical";
        }

        aslog(1) << "ProfileGuided [Phase 2]: cross-target without exec_hook; "
                 << "emitting analytical Roofline schedule (est_roofline=" << est_ms << " ms).\n";
        if (summary_comment_out != nullptr) {
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(3)
                << "// PGAS Summary: mode=analytical_roofline (cross-target), est_roofline="
                << est_ms << " ms, subgraphs=" << num_subgraphs << ", candidates_evaluated=0";
            *summary_comment_out = oss.str();
        }
        return roofline_winner;
    }

    const SearchTuningConfig &stune = options.tuning.search;
    std::map<std::string, FuncProfileMetrics> best_profile_metrics;
    FinalistSelectionResult finalists;

    if (stune.engine == SearchEngine::Groups) {
        finalists = run_groups_engine_phase3(
            pipeline, dag, trace, subgraphs, subgraph_pools,
            seed_state.baseline, eff_mode, seed_state.seed_wall_ns, seed_ptr,
            target, hw, options, timer, total_evals, best_profile_metrics,
            surrogate, decision_log);
    } else {
        // Phase 3: Simultaneous Subgraph Tournament, Skew Standalone Fallback, and Finalist Grafting.
        std::vector<std::vector<SubgraphVariantStats>> all_stats(static_cast<size_t>(num_subgraphs));
        for (int s = 0; s < num_subgraphs; ++s) {
            all_stats[static_cast<size_t>(s)].resize(subgraph_pools[static_cast<size_t>(s)].size());
        }

        std::vector<double> subgraph_sum_ns(static_cast<size_t>(num_subgraphs), 0.0);
        std::vector<TimedCandidate> phase3_timed;
        int successful_composite_runs = 0;

        const bool large_multi_sg_dag =
            (num_subgraphs >= 3 && static_cast<int>(dag.nodes.size()) >= 32);
        const double eff_reserve_frac =
            large_multi_sg_dag ?
                (std::max)(0.56, stune.phase3_reserve_fraction) :
                ((num_subgraphs > 1) ?
                     (target.has_gpu_feature() ? (std::max)(0.48, stune.phase3_reserve_fraction) :
                                                 (std::max)(0.42, stune.phase3_reserve_fraction)) :
                     stune.phase3_reserve_fraction);
        const double max_res_frac =
            large_multi_sg_dag ? 0.65 : ((target.has_gpu_feature() && num_subgraphs > 1) ? 0.58 : 0.50);
        const double min_res_sec =
            large_multi_sg_dag ?
                (std::max)(17.0, stune.phase3_min_reserve_sec) :
                ((num_subgraphs > 1) ? (std::max)(13.0, stune.phase3_min_reserve_sec) : stune.phase3_min_reserve_sec);
        const double phase3_reserve_sec = (std::min)(options.budget_sec * max_res_frac,
                                                     (std::max)(options.budget_sec * eff_reserve_frac, min_res_sec));

        const double t_p3a = timer.elapsed_sec();
        run_subgraph_tournament(pipeline, dag, subgraphs, subgraph_pools, target, hw, options,
                                timer, phase3_reserve_sec, surrogate, all_stats,
                                subgraph_sum_ns, phase3_timed, successful_composite_runs, total_evals, decision_log);
        if (decision_log != nullptr) {
            decision_log->record_phase("phase3a_composite_tournament", timer.elapsed_sec() - t_p3a, timer,
                                       "ok_rounds=" + std::to_string(successful_composite_runs));
        }

        const double t_p3b = timer.elapsed_sec();
        run_skew_standalone_fallback(pipeline, dag, subgraphs, subgraph_pools, target, hw, options,
                                     timer, phase3_reserve_sec, surrogate, all_stats, subgraph_sum_ns,
                                     successful_composite_runs, total_evals, decision_log);
        if (decision_log != nullptr) {
            decision_log->record_phase("phase3b_isolated_subgraphs", timer.elapsed_sec() - t_p3b, timer);
        }

        const std::vector<std::vector<int>> ranked_orders = select_best_subgraph_variants(
            dag, subgraphs, subgraph_pools, all_stats, seed_state.seed_metrics, best_profile_metrics, decision_log);

        const double t_p3c = timer.elapsed_sec();
        finalists = evaluate_grafted_finalists(
            pipeline, dag, subgraphs, subgraph_pools, ranked_orders, all_stats,
            seed_state.baseline, eff_mode, seed_state.seed_wall_ns, phase3_timed,
            target, hw, options, timer, total_evals, best_profile_metrics, surrogate, decision_log);
        if (decision_log != nullptr) {
            decision_log->record_phase("phase3c_grafted_finalists", timer.elapsed_sec() - t_p3c, timer);
        }

        // When host sampling `Target::Profile` was disabled (GPU, SME2, or >=22-node CPU pipelines),
        // measure isolated fusion groups so Phase 4 and `ScheduleExplainer` rank real hardware bottlenecks.
        if (best_profile_metrics.empty() && num_subgraphs >= 2 && !timer.expired(3.5)) {
            measure_group_profile_metrics(
                pipeline, dag, finalists.best_tree, target, hw, options, timer,
                /*reserve_sec=*/3.0, total_evals, best_profile_metrics, decision_log);
        }
    }

    // Phase 4: bottleneck-directed coordinate descent. Rounds repeat around the current best while
    // unmeasured neighbors remain and the budget allows, so time saved by cheaper compiles goes to
    // search. After a CPU improvement the new best is re-profiled so the next round targets its
    // slowest Funcs (GPU ranks without the host sampling profiler, which serializes launches).
    const double t_p4 = timer.elapsed_sec();
    int p4_rounds = 0;
    while (true) {
        const double before_ns = finalists.best_wall_ns;
        // Keep one full-pipeline compile in reserve for the confirmation measurement below.
        const double confirm_reserve_sec = full_pipeline_compile_sec(*decision_log);
        if (run_nnls_coordinate_descent(pipeline, dag, trace, target, hw, options, timer,
                                        surrogate, seed_state.baseline, best_profile_metrics,
                                        finalists.best_tree, finalists.best_wall_ns,
                                        finalists.timed_candidates, finalists.evaluated_hashes,
                                        total_evals, p4_rounds, confirm_reserve_sec, decision_log) == 0) {
            break;
        }
        ++p4_rounds;
        if (finalists.best_wall_ns < before_ns && !target.has_gpu_feature() && !timer.expired(1.5)) {
            const CandidateRunResult prof = evaluate_candidate(
                pipeline, finalists.best_tree, dag, target, hw, options,
                /*collect_profile_counters=*/true, timer.remaining_sec());
            ++total_evals;
            if (prof.succeeded && !prof.func_metrics.empty()) {
                best_profile_metrics = prof.func_metrics;
                record_surrogate_observations(surrogate, finalists.best_tree, dag, prof, hw);
            }
        }
    }
    if (decision_log != nullptr) {
        decision_log->record_phase("phase4_coordinate_descent", timer.elapsed_sec() - t_p4, timer,
                                   "rounds=" + std::to_string(p4_rounds));
    }

    // Confirmation: the emitted schedule is the winner re-legalized (`virtual_nodes`,
    // GPU block nesting) and given fast-path `.specialize()` guards. Time exactly that tree, with its
    // specializations compiled in, next to the measured winner under identical conditions and keep
    // the faster, so no unmeasured post-search transformation can make the result slower.
    ScheduleTree emitted = finalists.best_tree;
    apply_hardware_binding_and_legality(emitted, dag, &trace, target, hw, options.tuning.grammar);
    synthesize_fast_path_guards(emitted, dag, target, hw, options.tuning.grammar);
    const bool winner_measured = std::isfinite(finalists.best_wall_ns) && finalists.best_wall_ns > 0.0;
    if (!winner_measured) {
        finalists.best_tree = emitted;  // nothing measured: emit the legalized roofline pick
    } else if (emitted.structural_hash() != finalists.best_tree.structural_hash() && !timer.expired(1.0)) {
        Options confirm_opts = options;
        confirm_opts.compile_specializations = true;
        const double t_cf = timer.elapsed_sec();
        const std::vector<CandidateRunResult> confirm = evaluate_candidates_batch(
            pipeline, {emitted, finalists.best_tree}, dag, target, hw, confirm_opts,
            /*collect_profile_counters=*/false, timer.remaining_sec());
        record_batch_eval_summary(decision_log, "confirm_emitted", 2, timer.remaining_sec(),
                                  timer.elapsed_sec() - t_cf, confirm);
        const bool emitted_ok = confirm[0].succeeded && confirm[0].wall_time_ns > 0.0;
        const bool measured_ok = confirm[1].succeeded && confirm[1].wall_time_ns > 0.0;
        if (emitted_ok && (!measured_ok || confirm[0].wall_time_ns <= confirm[1].wall_time_ns)) {
            finalists.best_tree = emitted;
            finalists.best_wall_ns = confirm[0].wall_time_ns;
        } else if (measured_ok) {
            finalists.best_wall_ns = confirm[1].wall_time_ns;
        }
        aslog(1) << "ProfileGuided [Confirm]: emitted=" << (emitted_ok ? confirm[0].wall_time_ns * 1e-6 : -1.0)
                 << " ms, measured winner=" << (measured_ok ? confirm[1].wall_time_ns * 1e-6 : -1.0) << " ms.\n";
    }

    // Phase 5: Numerical Equivalence Verification & Summary.
    // Halide schedules preserve semantics by construction except race-condition directives, which
    // are always verified. Otherwise verification runs only when its cost -- four full-pipeline
    // compiles (reference and candidate, each a bounds query plus a JIT) at the observed compile
    // time -- fits in the remaining budget; with no compile observed the cost is unknown.
    constexpr double kVerificationCompiles = 4.0;
    const double t_p5 = timer.elapsed_sec();
    EquivalenceResult eq;
    ScheduleTree verified_winner = finalists.best_tree;
    const double compile_sec = full_pipeline_compile_sec(*decision_log);
    const bool affordable = compile_sec > 0.0 && timer.remaining_sec() >= kVerificationCompiles * compile_sec;
    if (!has_unsafe_race_directive(finalists.best_tree) && !affordable) {
        eq.equivalent = true;
        eq.mismatch_detail = "skipped_semantics_preserving";
        aslog(1) << "ProfileGuided [Phase 5]: skipping verification (" << kVerificationCompiles << " x "
                 << compile_sec << "s compiles do not fit in " << timer.remaining_sec()
                 << "s); the winner uses only semantics-preserving directives.\n";
    } else {
        verified_winner = select_verified_winner(
            pipeline, finalists.best_tree, finalists.best_wall_ns,
            seed_state.baseline, finalists.baseline_wall_ns,
            finalists.timed_candidates, dag, target, options, timer, eq);
    }
    if (decision_log != nullptr) {
        decision_log->record_phase("phase5_equivalence_verify", timer.elapsed_sec() - t_p5, timer,
                                   eq.mismatch_detail);
        const bool has_best = std::isfinite(finalists.best_wall_ns) && finalists.best_wall_ns > 0.0;
        const bool has_base = std::isfinite(finalists.baseline_wall_ns) && finalists.baseline_wall_ns > 0.0;
        decision_log->outcome_mode = has_best ? "profile_guided" : "budget_fallback";
        decision_log->total_candidates_evaluated = total_evals;
        decision_log->best_wall_ms = has_best ? (finalists.best_wall_ns * 1e-6) : -1.0;
        decision_log->baseline_wall_ms = has_base ? (finalists.baseline_wall_ns * 1e-6) : -1.0;
        decision_log->speedup_vs_baseline =
            (has_best && has_base) ? (finalists.baseline_wall_ns / finalists.best_wall_ns) : -1.0;
        decision_log->equivalence_verified = eq.equivalent;
        decision_log->equivalence_note = eq.mismatch_detail;
    }

    if (summary_comment_out != nullptr) {
        *summary_comment_out = format_summary_comment(
            finalists.best_wall_ns, finalists.baseline_wall_ns, num_subgraphs, total_evals, eq);
    }

    return verified_winner;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
