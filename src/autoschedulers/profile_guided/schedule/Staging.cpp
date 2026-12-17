#include "schedule/Staging.h"

#include "schedule/Schedule.h"

#include <algorithm>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

struct StagingLogCtx {
    ScheduleExecutionLog *log = nullptr;
    const std::map<std::string, int> *name_to_handle = nullptr;
    StagingHoistResolver custom_hoist_resolver;

    bool active() const {
        return log != nullptr;
    }

    int lookup_handle(const std::string &name) const {
        if (name_to_handle == nullptr || name.empty()) {
            return -1;
        }
        auto it = name_to_handle->find(name);
        return it != name_to_handle->end() ? it->second : -1;
    }

    int lookup_func_handle(const Func &fn) const {
        return lookup_handle(fn.name());
    }

    void begin_block() {
        if (!active()) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::BeginBlock;
        op.op = "begin_block";
        log->push(std::move(op));
    }

    void end_block() {
        if (!active()) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::EndBlock;
        op.op = "end_block";
        log->push(std::move(op));
    }

    int declare_in(int src_h,
                   const std::vector<int> &target_hs,
                   const char *preferred_name,
                   const char *args_arr = "") {
        if (!active() || src_h < 0) {
            return -1;
        }
        const int res_h = log->add_handle(
            LoggedHandle{LoggedHandleKind::InWrapperFunc, -1, -1, preferred_name, args_arr});
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::DeclareInWrapper;
        op.target_handle = src_h;
        op.result_handle = res_h;
        op.handle_list = target_hs;
        op.op = "in";
        log->push(std::move(op));
        return res_h;
    }

    void store_in(int h, MemoryType m) {
        if (!active() || h < 0) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::StoreIn;
        op.target_handle = h;
        op.mem_type = m;
        op.op = "store_in";
        log->push(std::move(op));
    }

    void compute_root(int h) {
        if (!active() || h < 0) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::ComputeRoot;
        op.target_handle = h;
        op.op = "compute_root";
        log->push(std::move(op));
    }

    void store_at(int h, int anchor_h, const Func &anchor, const std::string &anchor_name, const std::string &var) {
        if (!active() || h < 0 || (var != "__root" && anchor_h < 0)) {
            return;
        }
        const bool is_rv = (var != "__root") && is_rvar_on_func(anchor, var);
        if (!anchor_name.empty() && var != "__root") {
            log->resolved_rvar_vars[{anchor_name, var}] = is_rv;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::StoreAt;
        op.target_handle = h;
        op.ref_handle = anchor_h;
        op.vars.push_back(LoggedVarRef::named(var, is_rv));
        op.op = "store_at";
        log->push(std::move(op));
    }

    void compute_at(int h, int anchor_h, const Func &anchor, const std::string &anchor_name, const std::string &var) {
        if (!active() || h < 0 || anchor_h < 0) {
            return;
        }
        const bool is_rv = is_rvar_on_func(anchor, var);
        if (!anchor_name.empty()) {
            log->resolved_rvar_vars[{anchor_name, var}] = is_rv;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::ComputeAt;
        op.target_handle = h;
        op.ref_handle = anchor_h;
        op.vars.push_back(LoggedVarRef::named(var, is_rv));
        op.op = "compute_at";
        log->push(std::move(op));
    }

    void hoist_storage(int h, int anchor_h, const Func &anchor, const std::string &anchor_name, const std::string &var) {
        if (!active() || h < 0 || anchor_h < 0) {
            return;
        }
        const bool is_rv = is_rvar_on_func(anchor, var);
        if (!anchor_name.empty()) {
            log->resolved_rvar_vars[{anchor_name, var}] = is_rv;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::HoistStorage;
        op.target_handle = h;
        op.ref_handle = anchor_h;
        op.vars.push_back(LoggedVarRef::named(var, is_rv));
        op.op = "hoist_storage";
        log->push(std::move(op));
    }

    void align_storage(int h, LoggedVarRef v, int modulus) {
        if (!active() || h < 0) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::AlignStorage;
        op.target_handle = h;
        op.vars.push_back(std::move(v));
        op.int_val = modulus;
        op.op = "align_storage";
        log->push(std::move(op));
    }

    void bound_dim(int h, LoggedVarRef v, int extent, bool storage_only) {
        if (!active() || h < 0) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = storage_only ? ScheduleOpKind::BoundStorage : ScheduleOpKind::BoundExtent;
        op.target_handle = h;
        op.vars.push_back(std::move(v));
        op.int_val = extent;
        op.op = storage_only ? "bound_storage" : "bound_extent";
        log->push(std::move(op));
    }

    void split(int h, int stg, LoggedVarRef old_v, LoggedVarRef out_v, LoggedVarRef in_v, int factor, TailStrategy tail) {
        if (!active() || h < 0) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::Split;
        op.target_handle = h;
        op.stage_index = stg;
        op.vars = {std::move(old_v), std::move(out_v), std::move(in_v)};
        op.int_val = factor;
        op.tail = tail;
        op.op = "split";
        log->push(std::move(op));
    }

    void fuse(int h, int stg, LoggedVarRef v1, LoggedVarRef v2, LoggedVarRef vf) {
        if (!active() || h < 0) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::Fuse;
        op.target_handle = h;
        op.stage_index = stg;
        op.vars = {std::move(v1), std::move(v2), std::move(vf)};
        op.op = "fuse";
        log->push(std::move(op));
    }

    void reorder(int h, int stg, std::vector<LoggedVarRef> order) {
        if (!active() || h < 0 || order.size() < 2) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::Reorder;
        op.target_handle = h;
        op.stage_index = stg;
        op.vars = std::move(order);
        op.op = "reorder";
        log->push(std::move(op));
    }

    void bind(int h, int stg, LoopAnnotation ann, LoggedVarRef v) {
        if (!active() || h < 0 || ann == LoopAnnotation::Serial) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::LoopBind;
        op.target_handle = h;
        op.stage_index = stg;
        op.annotation = ann;
        op.vars.push_back(std::move(v));
        op.op = loop_annotation_name(ann);
        log->push(std::move(op));
    }

    void unroll_factored(int h, int stg, LoggedVarRef v, int factor, TailStrategy tail) {
        if (!active() || h < 0) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::UnrollFactored;
        op.target_handle = h;
        op.stage_index = stg;
        op.vars.push_back(std::move(v));
        op.int_val = factor;
        op.tail = tail;
        op.op = "unroll";
        log->push(std::move(op));
    }

    void compute_with(int h, int peer_h, LoggedVarRef v) {
        if (!active() || h < 0 || peer_h < 0) {
            return;
        }
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::ComputeWith;
        op.target_handle = h;
        op.ref_handle = peer_h;
        op.vars.push_back(std::move(v));
        op.op = "compute_with";
        log->push(std::move(op));
    }
};

// Resolves `vn.consumer_funcs` (other than `self_name`) to non-extern Func handles, in order.
std::vector<Func> resolve_consumer_targets(const StagingSpec &vn,
                                           const std::string &self_name,
                                           const std::map<std::string, Func> &name_to_func,
                                           const StagingLogCtx *lctx = nullptr,
                                           std::vector<int> *target_handles_out = nullptr) {
    std::vector<Func> targets;
    if (target_handles_out != nullptr) {
        target_handles_out->clear();
    }
    for (const std::string &cn : vn.consumer_funcs) {
        if (cn == self_name) {
            continue;
        }
        auto it = name_to_func.find(cn);
        if (it != name_to_func.end() && !it->second.is_extern()) {
            targets.push_back(it->second);
            if (target_handles_out != nullptr && lctx != nullptr) {
                const int h = lctx->lookup_handle(cn);
                target_handles_out->push_back(h >= 0 ? h : lctx->lookup_func_handle(it->second));
            }
        }
    }
    return targets;
}

// Side effects: Mutates `wrap` schedule in place and records into `lctx`.
void schedule_wrapper_tiling(Func &wrap,
                             int wrap_h,
                             const StagingSpec &vn,
                             const Target &target,
                             StagingLogCtx &lctx) {
    const std::vector<Var> w_args = wrap.args();
    if (!vn.stage_loads_in_registers && !vn.bound_extents.empty()) {
        for (const BoundExtentSpec &be : vn.bound_extents) {
            for (size_t d = 0; d < w_args.size(); ++d) {
                if (w_args[d].name() == be.dim_var && be.extent >= 1) {
                    if (be.storage_only) {
                        wrap.bound_storage(w_args[d], be.extent);
                    } else {
                        wrap.bound_extent(w_args[d], be.extent);
                    }
                    lctx.bound_dim(wrap_h, LoggedVarRef::wrapper_arg(wrap_h, static_cast<int>(d)),
                                   be.extent, be.storage_only);
                    break;
                }
            }
        }
    }
    if (!w_args.empty() && vn.align_modulus > 0) {
        wrap.align_storage(w_args[0], vn.align_modulus);
        lctx.align_storage(wrap_h, LoggedVarRef::wrapper_arg(wrap_h, 0), vn.align_modulus);
    }

    const int vec_w = (std::max)(1, vn.vec_lanes);
    if (!target.has_gpu_feature()) {
        if (vec_w >= 2 && !w_args.empty()) {
            Var pxo("pg_vg_xo"), pxi("pg_vg_xi");
            wrap.split(w_args[0], pxo, pxi, vec_w, TailStrategy::GuardWithIf)
                .vectorize(pxi);
            lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
                       LoggedVarRef::named("pg_vg_xo"), LoggedVarRef::named("pg_vg_xi"),
                       vec_w, TailStrategy::GuardWithIf);
            lctx.bind(wrap_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_vg_xi"));
        }
        return;
    }

    if (w_args.size() == 1) {
        const int b1 = (std::max)(2, vn.bx);
        if (vec_w >= 2) {
            Var pxo("pg_vg_xo"), pvec("pg_vg_xvec"), pxi("pg_vg_xi"), pv("pg_vg_xv");
            wrap.split(w_args[0], pxo, pvec, b1 * vec_w, TailStrategy::GuardWithIf)
                .split(pvec, pxi, pv, vec_w, TailStrategy::GuardWithIf)
                .reorder(pv, pxo, pxi)
                .vectorize(pv)
                .gpu_threads(pxi);
            lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
                       LoggedVarRef::named("pg_vg_xo"), LoggedVarRef::named("pg_vg_xvec"),
                       b1 * vec_w, TailStrategy::GuardWithIf);
            lctx.split(wrap_h, 0, LoggedVarRef::named("pg_vg_xvec"),
                       LoggedVarRef::named("pg_vg_xi"), LoggedVarRef::named("pg_vg_xv"),
                       vec_w, TailStrategy::GuardWithIf);
            lctx.reorder(wrap_h, 0, {LoggedVarRef::named("pg_vg_xv"), LoggedVarRef::named("pg_vg_xo"), LoggedVarRef::named("pg_vg_xi")});
            lctx.bind(wrap_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_vg_xv"));
            lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_vg_xi"));
            if (vn.unroll_outer >= 2) {
                wrap.unroll(pxo, vn.unroll_outer, TailStrategy::GuardWithIf);
                lctx.unroll_factored(wrap_h, 0, LoggedVarRef::named("pg_vg_xo"),
                                     vn.unroll_outer, TailStrategy::GuardWithIf);
            }
        } else {
            Var pxo("pg_vg_xo"), pxi("pg_vg_xi");
            wrap.split(w_args[0], pxo, pxi, b1, TailStrategy::GuardWithIf)
                .reorder(pxo, pxi)
                .gpu_threads(pxi);
            lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
                       LoggedVarRef::named("pg_vg_xo"), LoggedVarRef::named("pg_vg_xi"),
                       b1, TailStrategy::GuardWithIf);
            lctx.reorder(wrap_h, 0, {LoggedVarRef::named("pg_vg_xo"), LoggedVarRef::named("pg_vg_xi")});
            lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_vg_xi"));
        }
        return;
    }

    if (w_args.size() >= 3) {
        const int bx = (std::max)(2, vn.bx);
        const int by = (std::max)(1, vn.by);
        Var cur = w_args[0];
        LoggedVarRef cur_ref = LoggedVarRef::wrapper_arg(wrap_h, 0);
        Var pv("pg_vg_xv");
        if (vec_w >= 2) {
            Var pxo("pg_vg_xo");
            wrap.split(w_args[0], pxo, pv, vec_w, TailStrategy::GuardWithIf);
            lctx.split(wrap_h, 0, cur_ref, LoggedVarRef::named("pg_vg_xo"),
                       LoggedVarRef::named("pg_vg_xv"), vec_w, TailStrategy::GuardWithIf);
            cur = pxo;
            cur_ref = LoggedVarRef::named("pg_vg_xo");
        }
        for (size_t d = 1; d < w_args.size(); ++d) {
            const std::string nf_name = "pg_vg_f" + std::to_string(d);
            Var nf(nf_name);
            wrap.fuse(cur, w_args[d], nf);
            lctx.fuse(wrap_h, 0, cur_ref, LoggedVarRef::wrapper_arg(wrap_h, static_cast<int>(d)),
                      LoggedVarRef::named(nf_name));
            cur = nf;
            cur_ref = LoggedVarRef::named(nf_name);
        }
        Var pfo("pg_vg_fo"), pxi("pg_vg_xi");
        wrap.split(cur, pfo, pxi, bx, TailStrategy::GuardWithIf);
        lctx.split(wrap_h, 0, cur_ref, LoggedVarRef::named("pg_vg_fo"),
                   LoggedVarRef::named("pg_vg_xi"), bx, TailStrategy::GuardWithIf);
        if (by >= 2) {
            Var pfo2("pg_vg_fo2"), pyi("pg_vg_yi");
            wrap.split(pfo, pfo2, pyi, by, TailStrategy::GuardWithIf);
            lctx.split(wrap_h, 0, LoggedVarRef::named("pg_vg_fo"),
                       LoggedVarRef::named("pg_vg_fo2"), LoggedVarRef::named("pg_vg_yi"),
                       by, TailStrategy::GuardWithIf);
            if (vec_w >= 2) {
                wrap.reorder(pv, pfo2, pxi, pyi).vectorize(pv).gpu_threads(pxi).gpu_threads(pyi);
                lctx.reorder(wrap_h, 0, {LoggedVarRef::named("pg_vg_xv"), LoggedVarRef::named("pg_vg_fo2"), LoggedVarRef::named("pg_vg_xi"), LoggedVarRef::named("pg_vg_yi")});
                lctx.bind(wrap_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_vg_xv"));
            } else {
                wrap.reorder(pfo2, pxi, pyi).gpu_threads(pxi).gpu_threads(pyi);
                lctx.reorder(wrap_h, 0, {LoggedVarRef::named("pg_vg_fo2"), LoggedVarRef::named("pg_vg_xi"), LoggedVarRef::named("pg_vg_yi")});
            }
            lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_vg_xi"));
            lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_vg_yi"));
        } else {
            if (vec_w >= 2) {
                wrap.reorder(pv, pfo, pxi).vectorize(pv).gpu_threads(pxi);
                lctx.reorder(wrap_h, 0, {LoggedVarRef::named("pg_vg_xv"), LoggedVarRef::named("pg_vg_fo"), LoggedVarRef::named("pg_vg_xi")});
                lctx.bind(wrap_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_vg_xv"));
            } else {
                wrap.reorder(pfo, pxi).gpu_threads(pxi);
                lctx.reorder(wrap_h, 0, {LoggedVarRef::named("pg_vg_fo"), LoggedVarRef::named("pg_vg_xi")});
            }
            lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_vg_xi"));
        }
        return;
    }

    if (w_args.size() == 2) {
        const int bx = (std::max)(2, vn.bx);
        const int by = (std::max)(1, vn.by);
        Var pxo("pg_vg_xo"), pxi("pg_vg_xi"), pyo("pg_vg_yo"), pyi("pg_vg_yi");
        std::vector<VarOrRVar> order;
        std::vector<LoggedVarRef> lorder;
        const LoggedVarRef y_thr_ref =
            (by >= 2) ? LoggedVarRef::named("pg_vg_yi") : LoggedVarRef::wrapper_arg(wrap_h, 1);
        if (vec_w >= 2) {
            Var pvec("pg_vg_xvec"), pv("pg_vg_xv");
            wrap.split(w_args[0], pxo, pvec, bx * vec_w, TailStrategy::GuardWithIf)
                .split(pvec, pxi, pv, vec_w, TailStrategy::ShiftInwards);
            lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
                       LoggedVarRef::named("pg_vg_xo"), LoggedVarRef::named("pg_vg_xvec"),
                       bx * vec_w, TailStrategy::GuardWithIf);
            lctx.split(wrap_h, 0, LoggedVarRef::named("pg_vg_xvec"),
                       LoggedVarRef::named("pg_vg_xi"), LoggedVarRef::named("pg_vg_xv"),
                       vec_w, TailStrategy::ShiftInwards);
            if (by >= 2) {
                wrap.split(w_args[1], pyo, pyi, by, TailStrategy::GuardWithIf);
                lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 1),
                           LoggedVarRef::named("pg_vg_yo"), LoggedVarRef::named("pg_vg_yi"),
                           by, TailStrategy::GuardWithIf);
            }
            order.emplace_back(pv);
            lorder.push_back(LoggedVarRef::named("pg_vg_xv"));
            order.emplace_back(pxo);
            lorder.push_back(LoggedVarRef::named("pg_vg_xo"));
            if (by >= 2) {
                order.emplace_back(pyo);
                lorder.push_back(LoggedVarRef::named("pg_vg_yo"));
            }
            order.emplace_back(pxi);
            lorder.push_back(LoggedVarRef::named("pg_vg_xi"));
            order.emplace_back(by >= 2 ? pyi : w_args[1]);
            lorder.push_back(y_thr_ref);
            wrap.reorder(order).vectorize(pv).gpu_threads(pxi).gpu_threads(by >= 2 ? pyi : w_args[1]);
            lctx.reorder(wrap_h, 0, std::move(lorder));
            lctx.bind(wrap_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_vg_xv"));
            lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_vg_xi"));
            lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, y_thr_ref);
            if (by >= 2 && vn.unroll_outer >= 2) {
                wrap.unroll(pyo, vn.unroll_outer, TailStrategy::GuardWithIf);
                lctx.unroll_factored(wrap_h, 0, LoggedVarRef::named("pg_vg_yo"),
                                     vn.unroll_outer, TailStrategy::GuardWithIf);
            }
        } else {
            wrap.split(w_args[0], pxo, pxi, bx, TailStrategy::GuardWithIf);
            lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
                       LoggedVarRef::named("pg_vg_xo"), LoggedVarRef::named("pg_vg_xi"),
                       bx, TailStrategy::GuardWithIf);
            if (by >= 2) {
                wrap.split(w_args[1], pyo, pyi, by, TailStrategy::GuardWithIf);
                lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 1),
                           LoggedVarRef::named("pg_vg_yo"), LoggedVarRef::named("pg_vg_yi"),
                           by, TailStrategy::GuardWithIf);
            }
            order.emplace_back(pxo);
            lorder.push_back(LoggedVarRef::named("pg_vg_xo"));
            if (by >= 2) {
                order.emplace_back(pyo);
                lorder.push_back(LoggedVarRef::named("pg_vg_yo"));
            }
            order.emplace_back(pxi);
            lorder.push_back(LoggedVarRef::named("pg_vg_xi"));
            order.emplace_back(by >= 2 ? pyi : w_args[1]);
            lorder.push_back(y_thr_ref);
            wrap.reorder(order).gpu_threads(pxi).gpu_threads(by >= 2 ? pyi : w_args[1]);
            lctx.reorder(wrap_h, 0, std::move(lorder));
            lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_vg_xi"));
            lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, y_thr_ref);
        }
    }
}

// Turns every `from` loop of `f`'s stages into a serial loop. A `SelfWrapRoot` computes `f`
// inside its wrapper's parallel (CPU) or block (GPU) loop, where `f`'s own loops of that kind
// cannot nest.
void make_loops_serial(Func &f, ForType from) {
    auto demote = [&](std::vector<Dim> &dims) {
        for (Dim &d : dims) {
            if (d.for_type == from) {
                d.for_type = ForType::Serial;
                d.device_api = DeviceAPI::None;
            }
        }
    };
    if (f.function().has_pure_definition()) {
        demote(f.function().definition().schedule().dims());
    }
    for (int u = 0; u < static_cast<int>(f.function().updates().size()); ++u) {
        demote(f.function().update(u).schedule().dims());
    }
}

// Consumers that a `SelfWrapRoot` wrapper of `f` substitutes into: `vn.consumer_funcs`, or else
// every Func that calls `f`. Explicit handles make `f.in(targets)` eagerly substitute `Call`
// nodes even on `deep_copy`-cloned pipelines (where `follow_global_wrappers` is false).
std::vector<Func> self_wrap_targets(const Func &f,
                                    const StagingSpec &vn,
                                    const std::map<std::string, Func> &name_to_func,
                                    const StagingLogCtx *lctx = nullptr,
                                    std::vector<int> *target_handles_out = nullptr) {
    std::vector<Func> targets =
        resolve_consumer_targets(vn, f.name(), name_to_func, lctx, target_handles_out);
    if (targets.empty()) {
        std::set<std::string> seen_fn_names;
        for (const auto &[cname, cfn] : name_to_func) {
            if (cname == f.name() || cfn.is_extern() || !cfn.function().get_contents().defined() ||
                !seen_fn_names.insert(cfn.name()).second) {
                continue;
            }
            const auto calls = find_direct_calls(cfn.function());
            if (calls.count(f.name()) > 0) {
                targets.push_back(cfn);
                if (target_handles_out != nullptr && lctx != nullptr) {
                    const int h = lctx->lookup_handle(cname);
                    target_handles_out->push_back(h >= 0 ? h : lctx->lookup_func_handle(cfn));
                }
            }
        }
    }
    return targets;
}

// Spatially-pure multi-D scatter (`histogram(x, y, zi, c)`); `vn.scatter_dim` holds the scatter
// dim and `vn.scatter_x_tile` the `x` tile. `x` and the scatter dim (by `vn.bx`) are split into
// `GPUThread`s so `wrap` flushes contiguous `x` vectors while `f` executes shared-memory atomics
// at `wrap`'s fused block loop `pg_sw_bz`.
void apply_self_wrap_root_gpu_scatter(Func &f,
                                      int f_h,
                                      Func &wrap,
                                      int wrap_h,
                                      const StagingSpec &vn,
                                      StagingLogCtx &lctx) {
    const std::vector<Var> w_args = wrap.args();
    const int x_tile = (std::max)(1, vn.scatter_x_tile);
    const int s_dim = vn.scatter_dim;
    const int z_thr = (std::max)(kSelfWrapMinScatterThreads, vn.bx);
    Var wxo("pg_sw_xo"), wxi("pg_sw_xi"), wzo("pg_sw_zo"), wzi("pg_sw_zi");
    wrap.split(w_args[0], wxo, wxi, x_tile, TailStrategy::GuardWithIf)
        .split(w_args[s_dim], wzo, wzi, z_thr, TailStrategy::GuardWithIf);
    lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
               LoggedVarRef::named("pg_sw_xo"), LoggedVarRef::named("pg_sw_xi"),
               x_tile, TailStrategy::GuardWithIf);
    lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, s_dim),
               LoggedVarRef::named("pg_sw_zo"), LoggedVarRef::named("pg_sw_zi"),
               z_thr, TailStrategy::GuardWithIf);
    std::vector<Var> blk_vars = {wxo};
    std::vector<LoggedVarRef> blk_refs = {LoggedVarRef::named("pg_sw_xo")};
    for (size_t d = 1; d < w_args.size(); ++d) {
        if (static_cast<int>(d) == s_dim) {
            continue;
        }
        if (d + 1 == w_args.size() && w_args.size() >= 4) {
            continue;  // Keep trailing channel loop inside `pg_sw_bz`
        }
        blk_vars.push_back(w_args[d]);
        blk_refs.push_back(LoggedVarRef::wrapper_arg(wrap_h, static_cast<int>(d)));
    }
    Var cur_b = blk_vars[0];
    LoggedVarRef cur_ref = blk_refs[0];
    for (size_t k = 1; k < blk_vars.size(); ++k) {
        const std::string nxt_name = "pg_sw_bz_" + std::to_string(k);
        Var nxt(nxt_name);
        wrap.fuse(cur_b, blk_vars[k], nxt);
        lctx.fuse(wrap_h, 0, cur_ref, blk_refs[k], LoggedVarRef::named(nxt_name));
        cur_b = nxt;
        cur_ref = LoggedVarRef::named(nxt_name);
    }
    std::vector<VarOrRVar> word = {wxi, wzi, wzo};
    std::vector<LoggedVarRef> lword = {LoggedVarRef::named("pg_sw_xi"),
                                       LoggedVarRef::named("pg_sw_zi"),
                                       LoggedVarRef::named("pg_sw_zo")};
    if (w_args.size() >= 4 && s_dim != static_cast<int>(w_args.size()) - 1) {
        word.emplace_back(w_args.back());
        lword.push_back(LoggedVarRef::wrapper_arg(wrap_h, static_cast<int>(w_args.size() - 1)));
    }
    word.emplace_back(cur_b);
    lword.push_back(cur_ref);
    wrap.reorder(word).gpu_threads(wxi).gpu_threads(wzi).gpu_blocks(cur_b);
    lctx.reorder(wrap_h, 0, std::move(lword));
    lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_sw_xi"));
    lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_sw_zi"));
    lctx.bind(wrap_h, 0, LoopAnnotation::GPUBlock, cur_ref);

    const MemoryType mt = vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::GPUShared;
    f.store_in(mt).compute_at(wrap, cur_b);
    lctx.store_in(f_h, mt);
    lctx.compute_at(f_h, wrap_h, wrap, {}, cur_b.name());
    make_loops_serial(f, ForType::GPUBlock);
}

// GPU `SelfWrapRoot`: `wrap` runs `x` across a block's threads and the remaining dims across
// blocks; `f` is computed per block in shared memory.
void apply_self_wrap_root_gpu(Func &f,
                              int f_h,
                              Func &wrap,
                              int wrap_h,
                              const StagingSpec &vn,
                              StagingLogCtx &lctx) {
    const std::vector<Var> w_args = wrap.args();
    const int vec_w = (std::max)(1, vn.vec_lanes);
    const int threads = (std::max)(kSelfWrapMinGpuThreads, vn.bx);
    Var wxo("pg_sw_xo"), wxi("pg_sw_xi");
    // With one dim `wxo` is the block loop, so it must enclose the thread loop `wxi`.
    const bool one_dim = w_args.size() == 1;
    if (vec_w >= 2) {
        Var wxvec("pg_sw_xvec"), wxv("pg_sw_xv");
        wrap.split(w_args[0], wxo, wxvec, threads * vec_w, TailStrategy::GuardWithIf)
            .split(wxvec, wxi, wxv, vec_w, TailStrategy::GuardWithIf);
        lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
                   LoggedVarRef::named("pg_sw_xo"), LoggedVarRef::named("pg_sw_xvec"),
                   threads * vec_w, TailStrategy::GuardWithIf);
        lctx.split(wrap_h, 0, LoggedVarRef::named("pg_sw_xvec"),
                   LoggedVarRef::named("pg_sw_xi"), LoggedVarRef::named("pg_sw_xv"),
                   vec_w, TailStrategy::GuardWithIf);
        std::vector<VarOrRVar> word = one_dim ? std::vector<VarOrRVar>{wxv, wxi, wxo} :
                                                std::vector<VarOrRVar>{wxv, wxo, wxi};
        std::vector<LoggedVarRef> lword =
            one_dim ? std::vector<LoggedVarRef>{LoggedVarRef::named("pg_sw_xv"),
                                                LoggedVarRef::named("pg_sw_xi"),
                                                LoggedVarRef::named("pg_sw_xo")} :
                      std::vector<LoggedVarRef>{LoggedVarRef::named("pg_sw_xv"),
                                                LoggedVarRef::named("pg_sw_xo"),
                                                LoggedVarRef::named("pg_sw_xi")};
        for (size_t d = 1; d < w_args.size(); ++d) {
            word.emplace_back(w_args[d]);
            lword.push_back(LoggedVarRef::wrapper_arg(wrap_h, static_cast<int>(d)));
        }
        wrap.reorder(word).vectorize(wxv).gpu_threads(wxi);
        lctx.reorder(wrap_h, 0, std::move(lword));
        lctx.bind(wrap_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_sw_xv"));
        lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_sw_xi"));
    } else {
        wrap.split(w_args[0], wxo, wxi, threads, TailStrategy::GuardWithIf);
        lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
                   LoggedVarRef::named("pg_sw_xo"), LoggedVarRef::named("pg_sw_xi"),
                   threads, TailStrategy::GuardWithIf);
        std::vector<VarOrRVar> word = one_dim ? std::vector<VarOrRVar>{wxi, wxo} :
                                                std::vector<VarOrRVar>{wxo, wxi};
        std::vector<LoggedVarRef> lword =
            one_dim ? std::vector<LoggedVarRef>{LoggedVarRef::named("pg_sw_xi"),
                                                LoggedVarRef::named("pg_sw_xo")} :
                      std::vector<LoggedVarRef>{LoggedVarRef::named("pg_sw_xo"),
                                                LoggedVarRef::named("pg_sw_xi")};
        for (size_t d = 1; d < w_args.size(); ++d) {
            word.emplace_back(w_args[d]);
            lword.push_back(LoggedVarRef::wrapper_arg(wrap_h, static_cast<int>(d)));
        }
        wrap.reorder(word).gpu_threads(wxi);
        lctx.reorder(wrap_h, 0, std::move(lword));
        lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_sw_xi"));
    }

    std::string blk_anchor_var;
    LoggedVarRef blk_ref;
    if (w_args.size() == 1) {
        wrap.gpu_blocks(wxo);
        blk_anchor_var = wxo.name();
        blk_ref = LoggedVarRef::named("pg_sw_xo");
        lctx.bind(wrap_h, 0, LoopAnnotation::GPUBlock, blk_ref);
    } else if (w_args.size() == 2) {
        wrap.gpu_blocks(w_args[1]);
        blk_anchor_var = w_args[1].name();
        blk_ref = LoggedVarRef::wrapper_arg(wrap_h, 1);
        lctx.bind(wrap_h, 0, LoopAnnotation::GPUBlock, blk_ref);
    } else {
        Var cur = w_args[1];
        LoggedVarRef cur_ref = LoggedVarRef::wrapper_arg(wrap_h, 1);
        for (size_t d = 2; d < w_args.size(); ++d) {
            const std::string nxt_name = "pg_sw_bz_" + std::to_string(d);
            Var nxt(nxt_name);
            wrap.fuse(cur, w_args[d], nxt);
            lctx.fuse(wrap_h, 0, cur_ref, LoggedVarRef::wrapper_arg(wrap_h, static_cast<int>(d)),
                      LoggedVarRef::named(nxt_name));
            cur = nxt;
            cur_ref = LoggedVarRef::named(nxt_name);
        }
        wrap.gpu_blocks(cur);
        blk_anchor_var = cur.name();
        blk_ref = cur_ref;
        lctx.bind(wrap_h, 0, LoopAnnotation::GPUBlock, blk_ref);
    }

    const MemoryType mt = vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::GPUShared;
    f.store_in(mt);
    f.compute_at(wrap, Var(blk_anchor_var));
    lctx.store_in(f_h, mt);
    if (lctx.active() && f_h >= 0 && wrap_h >= 0) {
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::ComputeAt;
        op.target_handle = f_h;
        op.ref_handle = wrap_h;
        op.vars.push_back(blk_ref);
        op.op = "compute_at";
        lctx.log->push(std::move(op));
    }
    make_loops_serial(f, ForType::GPUBlock);
}

// CPU `SelfWrapRoot`: `wrap` is vectorized along `x` and parallel over its outermost dim; `f` is
// computed per parallel iteration on the stack.
void apply_self_wrap_root_cpu(Func &f,
                              int f_h,
                              Func &wrap,
                              int wrap_h,
                              const StagingSpec &vn,
                              StagingLogCtx &lctx) {
    const std::vector<Var> w_args = wrap.args();
    const int vec_w = (std::max)(1, vn.vec_lanes);
    Var wxo("pg_sw_xo"), wxi("pg_sw_xi");
    if (vec_w >= 2) {
        wrap.split(w_args[0], wxo, wxi, vec_w, TailStrategy::GuardWithIf)
            .vectorize(wxi);
        lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
                   LoggedVarRef::named("pg_sw_xo"), LoggedVarRef::named("pg_sw_xi"),
                   vec_w, TailStrategy::GuardWithIf);
        lctx.bind(wrap_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_sw_xi"));
    }
    std::string par_anchor;
    LoggedVarRef par_anchor_ref;
    if (w_args.size() >= 2) {
        const int back_idx = static_cast<int>(w_args.size() - 1);
        const int strip = (std::max)(1, vn.by);
        if (strip >= 2) {
            Var wyo("pg_sw_yo"), wyi("pg_sw_yi");
            wrap.split(w_args.back(), wyo, wyi, strip, TailStrategy::GuardWithIf)
                .parallel(wyo);
            lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, back_idx),
                       LoggedVarRef::named("pg_sw_yo"), LoggedVarRef::named("pg_sw_yi"),
                       strip, TailStrategy::GuardWithIf);
            lctx.bind(wrap_h, 0, LoopAnnotation::Parallel, LoggedVarRef::named("pg_sw_yo"));
            par_anchor = wyi.name();
            par_anchor_ref = LoggedVarRef::named("pg_sw_yi");
        } else {
            wrap.parallel(w_args.back());
            lctx.bind(wrap_h, 0, LoopAnnotation::Parallel, LoggedVarRef::wrapper_arg(wrap_h, back_idx));
            par_anchor = w_args.back().name();
            par_anchor_ref = LoggedVarRef::wrapper_arg(wrap_h, back_idx);
        }
    } else {
        const LoggedVarRef pv_ref =
            (vec_w >= 2) ? LoggedVarRef::named("pg_sw_xo") : LoggedVarRef::wrapper_arg(wrap_h, 0);
        wrap.parallel(vec_w >= 2 ? wxo : w_args[0]);
        lctx.bind(wrap_h, 0, LoopAnnotation::Parallel, pv_ref);
        par_anchor = (vec_w >= 2 ? wxo : w_args[0]).name();
        par_anchor_ref = pv_ref;
    }
    const MemoryType mt = vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::Stack;
    f.store_in(mt);
    f.compute_at(wrap, Var(par_anchor));
    lctx.store_in(f_h, mt);
    if (lctx.active() && f_h >= 0 && wrap_h >= 0) {
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = ScheduleOpKind::ComputeAt;
        op.target_handle = f_h;
        op.ref_handle = wrap_h;
        op.vars.push_back(par_anchor_ref);
        op.op = "compute_at";
        lctx.log->push(std::move(op));
    }
    // `f`'s root-stage `.parallel()` loops would fork inside `wrap`'s parallel loop and race on
    // the thread-local Stack buffer.
    make_loops_serial(f, ForType::Parallel);
}

void apply_self_wrap_root_gpu_tile(Func &f,
                                   int f_h,
                                   Func &wrap,
                                   int wrap_h,
                                   const Func &anchor,
                                   int anchor_h,
                                   const StagingSpec &vn,
                                   StagingLogCtx &lctx) {
    const std::vector<Var> w_args = wrap.args();
    if (w_args.size() < 2) {
        return;
    }
    const int tn = (std::max)(1, vn.bx);
    const int tm = (std::max)(1, vn.by);
    const int tiles_n = (std::max)(1, vn.reg_unroll_x);
    const int warps = (std::max)(1, vn.unroll_outer);
    wrap.compute_at(anchor, Var(vn.compute_at_var)).store_in(MemoryType::GPUShared);
    lctx.compute_at(wrap_h, anchor_h, anchor, vn.anchor_func, vn.compute_at_var);
    lctx.store_in(wrap_h, MemoryType::GPUShared);

    Var s_xt("pg_tw_xt"), s_xi("pg_tw_xi"), s_rxo("pg_tw_rxo"), s_mmxi("pg_tw_mmxi");
    Var s_ryo("pg_tw_ryo"), s_mmyi("pg_tw_mmyi");
    wrap.split(w_args[0], s_xt, s_xi, tn * tiles_n, TailStrategy::ShiftInwards)
        .split(s_xi, s_rxo, s_mmxi, tn, TailStrategy::ShiftInwards)
        .split(w_args[1], s_ryo, s_mmyi, tm, TailStrategy::ShiftInwards);
    lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 0),
               LoggedVarRef::named("pg_tw_xt"), LoggedVarRef::named("pg_tw_xi"),
               tn * tiles_n, TailStrategy::ShiftInwards);
    lctx.split(wrap_h, 0, LoggedVarRef::named("pg_tw_xi"),
               LoggedVarRef::named("pg_tw_rxo"), LoggedVarRef::named("pg_tw_mmxi"),
               tn, TailStrategy::ShiftInwards);
    lctx.split(wrap_h, 0, LoggedVarRef::wrapper_arg(wrap_h, 1),
               LoggedVarRef::named("pg_tw_ryo"), LoggedVarRef::named("pg_tw_mmyi"),
               tm, TailStrategy::ShiftInwards);

    std::vector<VarOrRVar> order = {s_mmxi, s_mmyi, s_rxo, s_ryo, s_xt};
    std::vector<LoggedVarRef> lorder = {LoggedVarRef::named("pg_tw_mmxi"),
                                        LoggedVarRef::named("pg_tw_mmyi"),
                                        LoggedVarRef::named("pg_tw_rxo"),
                                        LoggedVarRef::named("pg_tw_ryo"),
                                        LoggedVarRef::named("pg_tw_xt")};
    for (size_t d = 2; d < w_args.size(); ++d) {
        order.emplace_back(w_args[d]);
        lorder.push_back(LoggedVarRef::wrapper_arg(wrap_h, static_cast<int>(d)));
    }
    wrap.reorder(order).unroll(s_rxo).unroll(s_ryo).vectorize(s_mmxi).vectorize(s_mmyi);
    lctx.reorder(wrap_h, 0, std::move(lorder));
    lctx.bind(wrap_h, 0, LoopAnnotation::Unroll, LoggedVarRef::named("pg_tw_rxo"));
    lctx.bind(wrap_h, 0, LoopAnnotation::Unroll, LoggedVarRef::named("pg_tw_ryo"));
    lctx.bind(wrap_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_tw_mmxi"));
    lctx.bind(wrap_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_tw_mmyi"));
    if (warps > 1) {
        wrap.gpu_threads(s_xt);
        lctx.bind(wrap_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_tw_xt"));
    }
    f.store_in(MemoryType::Tile).compute_at(wrap, s_xt);
    f.unroll(Var("pg_rxo")).unroll(Var("pg_ryo"));
    lctx.store_in(f_h, MemoryType::Tile);
    lctx.compute_at(f_h, wrap_h, wrap, {}, "pg_tw_xt");
    lctx.bind(f_h, 0, LoopAnnotation::Unroll, LoggedVarRef::named("pg_rxo"));
    lctx.bind(f_h, 0, LoopAnnotation::Unroll, LoggedVarRef::named("pg_ryo"));
    if (f.num_update_definitions() > 0) {
        f.update(0).unroll(Var("pg_uxo")).unroll(Var("pg_uyo"));
        lctx.bind(f_h, 1, LoopAnnotation::Unroll, LoggedVarRef::named("pg_uxo"));
        lctx.bind(f_h, 1, LoopAnnotation::Unroll, LoggedVarRef::named("pg_uyo"));
    }
}

// Applies a `SelfWrapRoot` privatized staging wrapper (`Func w = f.in(); w.compute_root();
// f.store_in(Stack/GPUShared).compute_at(w, outer_var)`), keeping scatter/histogram updates
// inside L1D or `GPUShared` and flushing coalesced vectors once to DRAM.
void apply_self_wrap_root(Func &f,
                          int f_h,
                          const StagingSpec &vn,
                          const std::map<std::string, Func> &name_to_func,
                          const Target &target,
                          StagingLogCtx &lctx) {
    if (f.is_extern() || f.args().empty()) {
        return;
    }
    std::vector<int> target_hs;
    const std::vector<Func> targets = self_wrap_targets(f, vn, name_to_func, &lctx, &target_hs);
    if (targets.empty()) {
        // In an isolated subpipeline where `f` itself is the output, `f` must remain `compute_root`.
        return;
    }

    Func wrap = (targets.size() == 1) ? f.in(targets[0]) : f.in(targets);
    lctx.begin_block();
    const int wrap_h = lctx.declare_in(f_h, target_hs, "pg_sw", "pg_swa");
    if (target.has_gpu_feature() && vn.memory_type == MemoryType::Tile &&
        !vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
        auto anc_it = name_to_func.find(vn.anchor_func);
        if (anc_it != name_to_func.end() && !anc_it->second.is_extern()) {
            const int anc_h = lctx.lookup_handle(vn.anchor_func);
            apply_self_wrap_root_gpu_tile(f, f_h, wrap, wrap_h, anc_it->second, anc_h, vn, lctx);
            lctx.end_block();
            return;
        }
    }
    wrap.compute_root();
    lctx.compute_root(wrap_h);
    const size_t n_args = wrap.args().size();
    if (!target.has_gpu_feature()) {
        apply_self_wrap_root_cpu(f, f_h, wrap, wrap_h, vn, lctx);
    } else if (vn.scatter_dim >= 2 && static_cast<size_t>(vn.scatter_dim) < n_args && n_args >= 3) {
        apply_self_wrap_root_gpu_scatter(f, f_h, wrap, wrap_h, vn, lctx);
    } else {
        apply_self_wrap_root_gpu(f, f_h, wrap, wrap_h, vn, lctx);
    }
    lctx.end_block();
}

// Places wrapper or clone `w` at `anchor` per `vn` (`store_in`, `store_at`, `compute_at`, and,
// when `allow_hoist`, a legal `hoist_storage`).
void place_wrapper(Func &w,
                   int w_h,
                   const Func &anchor,
                   int anc_h,
                   const std::string &anchor_name,
                   const StagingSpec &vn,
                   bool allow_hoist,
                   StagingLogCtx &lctx) {
    if (vn.memory_type != MemoryType::Auto) {
        w.store_in(vn.memory_type);
        lctx.store_in(w_h, vn.memory_type);
    }
    if (!vn.store_at_var.empty()) {
        store_at_target(w, anchor, vn.store_at_var);
        lctx.store_at(w_h, anc_h, anchor, anchor_name, vn.store_at_var);
    }
    compute_at_target(w, anchor, vn.compute_at_var);
    lctx.compute_at(w_h, anc_h, anchor, anchor_name, vn.compute_at_var);
    if (allow_hoist && vn.hoist_storage &&
        vn.memory_type != MemoryType::Stack && vn.memory_type != MemoryType::Register) {
        const std::string &hoist_base = vn.store_at_var.empty() ? vn.compute_at_var : vn.store_at_var;
        const std::string hoist_v =
            lctx.custom_hoist_resolver ?
                lctx.custom_hoist_resolver(anchor_name, hoist_base) :
                resolve_legal_hoist_var(anchor, hoist_base);
        if (lctx.active() && !anchor_name.empty()) {
            lctx.log->resolved_hoist_vars[{anchor_name, hoist_base}] = hoist_v;
        }
        if (!hoist_v.empty() && hoist_v != vn.compute_at_var) {
            hoist_storage_target(w, anchor, hoist_v);
            lctx.hoist_storage(w_h, anc_h, anchor, anchor_name, hoist_v);
        }
    }
}

// Direct `GPUShared -> Register` wrapper on a producer already placed in `GPUShared`.
void apply_register_wrapper(Func &f,
                            int f_h,
                            const StagingSpec &vn,
                            const std::vector<Func> &targets,
                            const std::vector<int> &target_hs,
                            const Func &anchor,
                            int anc_h,
                            const std::string &anchor_name,
                            const Target &target,
                            StagingLogCtx &lctx) {
    Func reg_w = targets.empty() ? f.in() : f.in(targets[0]);
    lctx.begin_block();
    const std::vector<int> in_hs =
        targets.empty() ? std::vector<int>{} : std::vector<int>{target_hs[0]};
    const int reg_h = lctx.declare_in(f_h, in_hs, "pg_vgr", "pg_rva");
    const std::string &reg_var =
        vn.reg_compute_at_var.empty() ? vn.compute_at_var : vn.reg_compute_at_var;
    compute_at_target(reg_w, anchor, reg_var);
    lctx.compute_at(reg_h, anc_h, anchor, anchor_name, reg_var);
    const auto rw_args = reg_w.args();
    const int rvec = (std::max)(1, vn.reg_vec_lanes);
    if (!target.has_gpu_feature() || rw_args.empty()) {
        lctx.end_block();
        return;
    }
    reg_w.store_in(MemoryType::Register);
    lctx.store_in(reg_h, MemoryType::Register);
    int dim0_bound = 0;
    for (const BoundExtentSpec &be : vn.bound_extents) {
        for (size_t d = 0; d < rw_args.size(); ++d) {
            if (rw_args[d].name() == be.dim_var && be.extent >= 1) {
                if (be.storage_only) {
                    reg_w.bound_storage(rw_args[d], be.extent);
                } else {
                    reg_w.bound_extent(rw_args[d], be.extent);
                }
                lctx.bound_dim(reg_h, LoggedVarRef::wrapper_arg(reg_h, static_cast<int>(d)),
                               be.extent, be.storage_only);
                if (d == 0) {
                    dim0_bound = be.extent;
                }
            }
        }
    }
    if (rvec >= 2 && (dim0_bound == 0 || dim0_bound >= rvec)) {
        const TailStrategy tail =
            (dim0_bound > 0 && (dim0_bound % rvec) != 0) ? TailStrategy::ShiftInwards : TailStrategy::RoundUp;
        Var rxo("pg_vgr_xo"), rxi("pg_vgr_xi");
        reg_w.split(rw_args[0], rxo, rxi, rvec, tail)
            .vectorize(rxi)
            .unroll(rxo);
        lctx.split(reg_h, 0, LoggedVarRef::wrapper_arg(reg_h, 0),
                   LoggedVarRef::named("pg_vgr_xo"), LoggedVarRef::named("pg_vgr_xi"),
                   rvec, tail);
        lctx.bind(reg_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_vgr_xi"));
        lctx.bind(reg_h, 0, LoopAnnotation::Unroll, LoggedVarRef::named("pg_vgr_xo"));
    } else if (!vn.bound_extents.empty() && vn.bound_extents[0].extent >= 2) {
        reg_w.unroll(rw_args[0]);
        lctx.bind(reg_h, 0, LoopAnnotation::Unroll, LoggedVarRef::wrapper_arg(reg_h, 0));
    }
    for (size_t d = 1; d < rw_args.size(); ++d) {
        const bool has_be_unroll =
            (d < vn.bound_extents.size() && vn.bound_extents[d].extent >= 2);
        const bool has_y_unroll = (d == 1 && vn.reg_unroll_y >= 2);
        if (has_be_unroll || has_y_unroll) {
            reg_w.unroll(rw_args[d]);
            lctx.bind(reg_h, 0, LoopAnnotation::Unroll,
                      LoggedVarRef::wrapper_arg(reg_h, static_cast<int>(d)));
        }
    }
    lctx.end_block();
}

// Second-level staging of a `WrapEdge` wrapper into registers (GPU) or a stack tile (CPU)
// computed at `consumer`'s `reg_compute_at_var`.
void apply_wrap_edge_register_stage(Func &wrap,
                                    int wrap_h,
                                    const StagingSpec &vn,
                                    const Func &consumer,
                                    int consumer_h,
                                    const std::string &consumer_name,
                                    const Target &target,
                                    StagingLogCtx &lctx) {
    Func reg_w = wrap.in(consumer);
    lctx.begin_block();
    const int reg_h = lctx.declare_in(wrap_h, {consumer_h}, "pg_vgr", "pg_rva");
    compute_at_target(reg_w, consumer, vn.reg_compute_at_var);
    lctx.compute_at(reg_h, consumer_h, consumer, consumer_name, vn.reg_compute_at_var);
    const auto rw_args = reg_w.args();
    const int rvec = (std::max)(1, vn.reg_vec_lanes);
    if (!target.has_gpu_feature()) {
        reg_w.store_in(MemoryType::Stack);
        lctx.store_in(reg_h, MemoryType::Stack);
        if (!rw_args.empty() && rvec >= 2) {
            Var rxo("pg_vgr_xo"), rxi("pg_vgr_xi");
            reg_w.split(rw_args[0], rxo, rxi, rvec, TailStrategy::RoundUp).vectorize(rxi);
            lctx.split(reg_h, 0, LoggedVarRef::wrapper_arg(reg_h, 0),
                       LoggedVarRef::named("pg_vgr_xo"), LoggedVarRef::named("pg_vgr_xi"),
                       rvec, TailStrategy::RoundUp);
            lctx.bind(reg_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_vgr_xi"));
        }
        if (rw_args.size() >= 2 && vn.reg_unroll_y >= 2) {
            reg_w.unroll(rw_args[1], vn.reg_unroll_y, TailStrategy::GuardWithIf);
            lctx.unroll_factored(reg_h, 0, LoggedVarRef::wrapper_arg(reg_h, 1),
                                 vn.reg_unroll_y, TailStrategy::GuardWithIf);
        }
        lctx.end_block();
        return;
    }
    if (rw_args.empty()) {
        lctx.end_block();
        return;
    }
    // Two-level GPUShared -> Register staging: pin all N-D extents to compile-time
    // constants and store_in(MemoryType::Register) so Halide lowers to PTX registers
    // without `.local` spills.
    reg_w.store_in(MemoryType::Register);
    lctx.store_in(reg_h, MemoryType::Register);
    auto reg_bound_for_dim = [&](size_t d) -> int {
        if (d < vn.bound_extents.size() && vn.bound_extents[d].extent >= 1) {
            return vn.bound_extents[d].extent;
        }
        if (d == 0) {
            return rvec * (std::max)(1, vn.reg_unroll_x);
        }
        if (d == 1) {
            return (std::max)(1, vn.reg_unroll_y);
        }
        return 1;
    };
    for (size_t d = 0; d < rw_args.size(); ++d) {
        const int ext = reg_bound_for_dim(d);
        const bool storage_only =
            (d < vn.bound_extents.size() && vn.bound_extents[d].extent >= 1 && vn.bound_extents[d].storage_only);
        if (!vn.bound_extents.empty() || d == 0 || (d == 1 && ext >= 2)) {
            if (storage_only) {
                reg_w.bound_storage(rw_args[d], ext);
            } else {
                reg_w.bound_extent(rw_args[d], ext);
            }
            lctx.bound_dim(reg_h, LoggedVarRef::wrapper_arg(reg_h, static_cast<int>(d)), ext, storage_only);
        }
    }
    const int dim0_bound = reg_bound_for_dim(0);
    if (rvec >= 2 && dim0_bound >= rvec) {
        const TailStrategy tail =
            (dim0_bound % rvec != 0) ? TailStrategy::ShiftInwards : TailStrategy::RoundUp;
        Var rxo("pg_vgr_xo"), rxi("pg_vgr_xi");
        reg_w.split(rw_args[0], rxo, rxi, rvec, tail)
            .vectorize(rxi)
            .unroll(rxo);
        lctx.split(reg_h, 0, LoggedVarRef::wrapper_arg(reg_h, 0),
                   LoggedVarRef::named("pg_vgr_xo"), LoggedVarRef::named("pg_vgr_xi"),
                   rvec, tail);
        lctx.bind(reg_h, 0, LoopAnnotation::Vectorize, LoggedVarRef::named("pg_vgr_xi"));
        lctx.bind(reg_h, 0, LoopAnnotation::Unroll, LoggedVarRef::named("pg_vgr_xo"));
    } else if (dim0_bound >= 2) {
        reg_w.unroll(rw_args[0]);
        lctx.bind(reg_h, 0, LoopAnnotation::Unroll, LoggedVarRef::wrapper_arg(reg_h, 0));
    }
    for (size_t d = 1; d < rw_args.size(); ++d) {
        if (reg_bound_for_dim(d) >= 2) {
            reg_w.unroll(rw_args[d]);
            lctx.bind(reg_h, 0, LoopAnnotation::Unroll,
                      LoggedVarRef::wrapper_arg(reg_h, static_cast<int>(d)));
        }
    }
    lctx.end_block();
}

// `WrapEdge`: `f.in(consumers)` (or `f.in()`) staged at the anchor consumer's `compute_at_var`.
void apply_wrap_edge(Func &f,
                     int f_h,
                     const FuncScheduleSpec &spec,
                     const StagingSpec &vn,
                     const std::map<std::string, Func> &name_to_func,
                     const Target &target,
                     StagingLogCtx &lctx) {
    const std::string eff_anchor = vn.effective_anchor_func();
    if (eff_anchor.empty() || vn.compute_at_var.empty()) {
        return;
    }
    auto anc_it = name_to_func.find(eff_anchor);
    if (anc_it == name_to_func.end() || anc_it->second.is_extern()) {
        return;
    }
    const int anc_h = lctx.lookup_handle(eff_anchor);
    std::vector<int> target_hs;
    const std::vector<Func> targets =
        resolve_consumer_targets(vn, spec.func_name, name_to_func, &lctx, &target_hs);
    if (!vn.consumer_funcs.empty() && targets.empty()) {
        return;
    }
    if (vn.memory_type == MemoryType::Register && vn.stage_loads_in_registers &&
        (targets.size() == 1 || vn.consumer_funcs.empty())) {
        apply_register_wrapper(
            f, f_h, vn, targets, target_hs, anc_it->second, anc_h, eff_anchor, target, lctx);
        return;
    }
    Func wrap = targets.empty() ?
                    f.in() :
                    (targets.size() == 1 ? f.in(targets[0]) : f.in(targets));
    lctx.begin_block();
    const int wrap_h = lctx.declare_in(f_h, target_hs, "pg_vw", "pg_va");
    place_wrapper(wrap, wrap_h, anc_it->second, anc_h, eff_anchor, vn,
                  /*allow_hoist=*/!target.has_gpu_feature(), lctx);
    schedule_wrapper_tiling(wrap, wrap_h, vn, target, lctx);
    if (!vn.compute_with_peer_func.empty() && vn.compute_with_peer_func != spec.func_name &&
        targets.size() == 1 && !wrap.args().empty()) {
        auto peer_it = name_to_func.find(vn.compute_with_peer_func);
        if (peer_it != name_to_func.end() && !peer_it->second.is_extern()) {
            Func peer_fn = peer_it->second;
            Func peer_wrap = peer_fn.in(targets[0]);
            wrap.compute_with(peer_wrap, Var("pg_vg_xi"));
            const int peer_fn_h = lctx.lookup_handle(vn.compute_with_peer_func);
            lctx.begin_block();
            const int peer_w_h = lctx.declare_in(peer_fn_h, {target_hs[0]}, "pg_peer_vw", "");
            lctx.compute_with(wrap_h, peer_w_h, LoggedVarRef::named("pg_vg_xi"));
            lctx.end_block();
        }
    }
    if (vn.stage_loads_in_registers && !vn.reg_compute_at_var.empty() && targets.size() == 1) {
        const std::string cons_name = !vn.consumer_funcs.empty() ? vn.consumer_funcs[0] : eff_anchor;
        apply_wrap_edge_register_stage(
            wrap, wrap_h, vn, targets[0], target_hs[0], cons_name, target, lctx);
    }
    lctx.end_block();
}

// `SplitCone`: schedules the pre-split `clone_in` handle `cl` at the anchor consumer.
void apply_split_cone(Func &cl,
                      int cl_h,
                      const StagingSpec &vn,
                      const std::map<std::string, Func> &name_to_func,
                      const Target &target,
                      StagingLogCtx &lctx) {
    const std::string eff_anchor = vn.effective_anchor_func();
    if (!cl.defined() || eff_anchor.empty() || vn.compute_at_var.empty()) {
        return;
    }
    auto anc_it = name_to_func.find(eff_anchor);
    if (anc_it == name_to_func.end() || anc_it->second.is_extern()) {
        return;
    }
    const int anc_h = lctx.lookup_handle(eff_anchor);
    lctx.begin_block();
    place_wrapper(cl, cl_h, anc_it->second, anc_h, eff_anchor, vn, /*allow_hoist=*/true, lctx);
    schedule_wrapper_tiling(cl, cl_h, vn, target, lctx);
    lctx.end_block();
}

// `FactorReduction`: overrides placement, storage, and GPU launch tiling of the rfactor intermediate `intm`.
void apply_factor_reduction(Func &intm,
                            int intm_h,
                            const StagingSpec &vn,
                            const std::map<std::string, Func> &name_to_func,
                            const Target &target,
                            StagingLogCtx &lctx) {
    if (vn.memory_type != MemoryType::Auto) {
        intm.store_in(vn.memory_type);
        lctx.store_in(intm_h, vn.memory_type);
    }
    if (!vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
        auto anc_it = name_to_func.find(vn.anchor_func);
        if (anc_it != name_to_func.end() && !anc_it->second.is_extern()) {
            const int anc_h = lctx.lookup_handle(vn.anchor_func);
            if (!vn.store_at_var.empty()) {
                store_at_target(intm, anc_it->second, vn.store_at_var);
                lctx.store_at(intm_h, anc_h, anc_it->second, vn.anchor_func, vn.store_at_var);
            }
            compute_at_target(intm, anc_it->second, vn.compute_at_var);
            lctx.compute_at(intm_h, anc_h, anc_it->second, vn.anchor_func, vn.compute_at_var);
        }
    }
    if (!intm.args().empty() && vn.align_modulus > 0) {
        intm.align_storage(intm.args()[0], vn.align_modulus);
        lctx.align_storage(intm_h, LoggedVarRef::wrapper_arg(intm_h, 0), vn.align_modulus);
    }
    if (vn.anchor_func.empty() && target.has_gpu_feature() && vn.bx >= 2 && !intm.args().empty()) {
        const std::vector<Var> i_args = intm.args();
        const int helper_idx = static_cast<int>(i_args.size()) - 1;
        const int b_thr = std::clamp(vn.bx, 2, 32);
        const int max_extra_blk = (std::min)(helper_idx, kMaxGpuLoopDims - 1);
        Var rf_bo("pg_rf_bo"), rf_ti("pg_rf_ti");

        intm.split(i_args[static_cast<size_t>(helper_idx)], rf_bo, rf_ti, b_thr,
                   TailStrategy::GuardWithIf);
        lctx.split(intm_h, 0, LoggedVarRef::wrapper_arg(intm_h, helper_idx),
                   LoggedVarRef::named("pg_rf_bo"), LoggedVarRef::named("pg_rf_ti"),
                   b_thr, TailStrategy::GuardWithIf);
        if (max_extra_blk > 0) {
            std::vector<VarOrRVar> s0_order;
            std::vector<LoggedVarRef> ls0_order;
            for (int d = max_extra_blk; d < helper_idx; ++d) {
                s0_order.emplace_back(i_args[static_cast<size_t>(d)]);
                ls0_order.push_back(LoggedVarRef::wrapper_arg(intm_h, d));
            }
            s0_order.emplace_back(rf_ti);
            ls0_order.push_back(LoggedVarRef::named("pg_rf_ti"));
            s0_order.emplace_back(rf_bo);
            ls0_order.push_back(LoggedVarRef::named("pg_rf_bo"));
            for (int d = 0; d < max_extra_blk; ++d) {
                s0_order.emplace_back(i_args[static_cast<size_t>(d)]);
                ls0_order.push_back(LoggedVarRef::wrapper_arg(intm_h, d));
            }
            intm.reorder(s0_order);
            lctx.reorder(intm_h, 0, std::move(ls0_order));
        }
        intm.gpu_blocks(rf_bo).gpu_threads(rf_ti);
        lctx.bind(intm_h, 0, LoopAnnotation::GPUBlock, LoggedVarRef::named("pg_rf_bo"));
        lctx.bind(intm_h, 0, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_rf_ti"));
        for (int d = 0; d < max_extra_blk; ++d) {
            intm.gpu_blocks(i_args[static_cast<size_t>(d)]);
            lctx.bind(intm_h, 0, LoopAnnotation::GPUBlock, LoggedVarRef::wrapper_arg(intm_h, d));
        }

        if (intm.num_update_definitions() > 0) {
            Stage upd0 = intm.update(0);
            upd0.split(i_args[static_cast<size_t>(helper_idx)], rf_bo, rf_ti, b_thr,
                       TailStrategy::GuardWithIf);
            lctx.split(intm_h, 1, LoggedVarRef::wrapper_arg(intm_h, helper_idx),
                       LoggedVarRef::named("pg_rf_bo"), LoggedVarRef::named("pg_rf_ti"),
                       b_thr, TailStrategy::GuardWithIf);

            if (helper_idx > max_extra_blk) {
                std::vector<VarOrRVar> u_order;
                std::vector<LoggedVarRef> lu_order;
                const auto &udims = upd0.get_schedule().dims();
                for (size_t di = 0; di < udims.size(); ++di) {
                    const Dim &dm = udims[di];
                    if (dm.is_rvar()) {
                        u_order.emplace_back(RVar(short_dim_name(dm.var)));
                        if (intm_h >= 0) {
                            lu_order.push_back(
                                LoggedVarRef::stage_dim(intm_h, /*stg_idx=*/1, static_cast<int>(di), true));
                        }
                    }
                }
                for (int d = max_extra_blk; d < helper_idx; ++d) {
                    if (find_dims_entry(udims, i_args[static_cast<size_t>(d)].name()) != nullptr) {
                        u_order.emplace_back(i_args[static_cast<size_t>(d)]);
                        lu_order.push_back(LoggedVarRef::wrapper_arg(intm_h, d));
                    }
                }
                u_order.emplace_back(rf_ti);
                lu_order.push_back(LoggedVarRef::named("pg_rf_ti"));
                u_order.emplace_back(rf_bo);
                lu_order.push_back(LoggedVarRef::named("pg_rf_bo"));
                for (int d = 0; d < max_extra_blk; ++d) {
                    if (find_dims_entry(udims, i_args[static_cast<size_t>(d)].name()) != nullptr) {
                        u_order.emplace_back(i_args[static_cast<size_t>(d)]);
                        lu_order.push_back(LoggedVarRef::wrapper_arg(intm_h, d));
                    }
                }
                if (u_order.size() >= 2) {
                    upd0.reorder(u_order);
                    lctx.reorder(intm_h, 1, std::move(lu_order));
                }
            }

            upd0.gpu_blocks(rf_bo).gpu_threads(rf_ti);
            lctx.bind(intm_h, 1, LoopAnnotation::GPUBlock, LoggedVarRef::named("pg_rf_bo"));
            lctx.bind(intm_h, 1, LoopAnnotation::GPUThread, LoggedVarRef::named("pg_rf_ti"));
            for (int d = 0; d < max_extra_blk; ++d) {
                if (find_dims_entry(upd0.get_schedule().dims(), i_args[static_cast<size_t>(d)].name()) != nullptr) {
                    upd0.gpu_blocks(i_args[static_cast<size_t>(d)]);
                    lctx.bind(intm_h, 1, LoopAnnotation::GPUBlock, LoggedVarRef::wrapper_arg(intm_h, d));
                }
            }
        }
    }
}

}  // namespace

bool will_apply_self_wrap_root(const Func &f,
                               const FuncScheduleSpec &spec,
                               const std::map<std::string, Func> &name_to_func,
                               const Target &target) {
    if (spec.stagings.empty() || f.is_extern() || f.args().empty()) {
        return false;
    }
    for (const StagingSpec &vn : spec.stagings) {
        if (vn.kind != StagingKind::SelfWrapRoot || !staging_applies_to_target(vn, target)) {
            continue;
        }
        if (!self_wrap_targets(f, vn, name_to_func).empty()) {
            return true;
        }
    }
    return false;
}

std::vector<std::vector<Func>> create_clone_handles(
    const std::vector<FuncScheduleSpec> &funcs,
    std::vector<Func> &idx_to_func,
    const std::map<std::string, Func> &name_to_func,
    const std::vector<size_t> *emit_order,
    const std::vector<int> *idx_to_handle,
    const std::map<std::string, int> *name_to_handle,
    std::vector<std::vector<int>> *clone_handle_ids_out,
    ScheduleExecutionLog *exec_log) {
    std::vector<std::vector<Func>> out(funcs.size());
    if (clone_handle_ids_out != nullptr) {
        clone_handle_ids_out->assign(funcs.size(), {});
    }
    StagingLogCtx lctx{exec_log, name_to_handle, {}};

    std::vector<size_t> default_order;
    if (emit_order == nullptr) {
        default_order.resize(funcs.size());
        for (size_t i = 0; i < funcs.size(); ++i) {
            default_order[i] = i;
        }
        emit_order = &default_order;
    }

    for (size_t i : *emit_order) {
        const FuncScheduleSpec &spec = funcs[i];
        Func &f = idx_to_func[i];
        if (spec.stagings.empty() || f.is_extern()) {
            continue;
        }
        const int src_h =
            (idx_to_handle != nullptr && i < idx_to_handle->size()) ? (*idx_to_handle)[i] : -1;
        for (const StagingSpec &vn : spec.stagings) {
            if (vn.kind != StagingKind::SplitCone) {
                out[i].emplace_back();
                if (clone_handle_ids_out != nullptr) {
                    (*clone_handle_ids_out)[i].push_back(-1);
                }
                continue;
            }
            std::vector<int> target_hs;
            const std::vector<Func> targets =
                resolve_consumer_targets(vn, spec.func_name, name_to_func, &lctx, &target_hs);
            if (targets.empty() || vn.compute_at_var.empty()) {
                out[i].emplace_back();
                if (clone_handle_ids_out != nullptr) {
                    (*clone_handle_ids_out)[i].push_back(-1);
                }
                continue;
            }
            Func cl = (targets.size() == 1) ? f.clone_in(targets[0]) : f.clone_in(targets);
            out[i].push_back(std::move(cl));
            int cl_h = -1;
            if (exec_log != nullptr && src_h >= 0) {
                const std::string base =
                    (!spec.func_name.empty() ? spec.func_name : f.name()) + "_vclone";
                cl_h = exec_log->add_handle(
                    LoggedHandle{LoggedHandleKind::CloneFunc, -1, static_cast<int>(i), base, "pg_va"});
                RecordedScheduleOp op;
                op.pass = ScheduleOpPass::CloneDecls;
                op.kind = ScheduleOpKind::DeclareCloneIn;
                op.func_name = spec.func_name;
                op.target_handle = src_h;
                op.result_handle = cl_h;
                op.handle_list = std::move(target_hs);
                op.op = "clone_in";
                exec_log->push(std::move(op));
            }
            if (clone_handle_ids_out != nullptr) {
                (*clone_handle_ids_out)[i].push_back(cl_h);
            }
        }
    }
    return out;
}

void apply_staging_to_pipeline(
    Func &f,
    const FuncScheduleSpec &spec,
    std::vector<Func> &clone_handles,
    std::map<int, Func> &rfactor_handles,
    const std::map<std::string, Func> &name_to_func,
    const Target &target,
    int func_handle,
    const std::vector<int> *clone_handle_ids,
    const std::map<int, int> *rfactor_handle_ids,
    const std::map<std::string, int> *name_to_handle,
    ScheduleExecutionLog *exec_log,
    const StagingHoistResolver &custom_hoist_resolver) {
    if (spec.stagings.empty() || f.is_extern()) {
        return;
    }

    StagingLogCtx lctx{exec_log, name_to_handle, custom_hoist_resolver};
    for (size_t vi = 0; vi < spec.stagings.size(); ++vi) {
        const StagingSpec &vn = spec.stagings[vi];
        if (!staging_applies_to_target(vn, target)) {
            continue;
        }

        switch (vn.kind) {
        case StagingKind::SelfWrapRoot:
            apply_self_wrap_root(f, func_handle, vn, name_to_func, target, lctx);
            break;
        case StagingKind::WrapEdge:
            apply_wrap_edge(f, func_handle, spec, vn, name_to_func, target, lctx);
            break;
        case StagingKind::SplitCone:
            if (vi < clone_handles.size()) {
                const int cl_h =
                    (clone_handle_ids != nullptr && vi < clone_handle_ids->size()) ?
                        (*clone_handle_ids)[vi] :
                        -1;
                apply_split_cone(clone_handles[vi], cl_h, vn, name_to_func, target, lctx);
            }
            break;
        case StagingKind::FactorReduction: {
            auto rf_it = rfactor_handles.find(vn.stage_index);
            if (rf_it != rfactor_handles.end() && rf_it->second.defined()) {
                int rf_h = -1;
                if (rfactor_handle_ids != nullptr) {
                    auto h_it = rfactor_handle_ids->find(vn.stage_index);
                    if (h_it != rfactor_handle_ids->end()) {
                        rf_h = h_it->second;
                    }
                }
                apply_factor_reduction(rf_it->second, rf_h, vn, name_to_func, target, lctx);
            }
            break;
        }
        }
    }
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
