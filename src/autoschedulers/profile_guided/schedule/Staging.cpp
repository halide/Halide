#include "schedule/Staging.h"

#include "schedule/Directives.h"
#include "schedule/Schedule.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool parse_nonneg_index(const std::string &s, size_t pos, int *out) {
    if (pos >= s.size()) {
        return false;
    }
    int val = 0;
    for (size_t i = pos; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (!std::isdigit(c)) {
            return false;
        }
        val = val * 10 + static_cast<int>(c - '0');
    }
    *out = val;
    return true;
}

int resolve_wrapper_pure_dim(const std::vector<Var> &w_args, const std::string &tok) {
    int idx = -1;
    if (!tok.empty() && tok[0] == '$' && parse_nonneg_index(tok, 1, &idx)) {
        return (idx >= 0 && static_cast<size_t>(idx) < w_args.size()) ? idx : -1;
    }
    for (size_t d = 0; d < w_args.size(); ++d) {
        if (w_args[d].name() == tok) {
            return static_cast<int>(d);
        }
    }
    return -1;
}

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

    RecordedScheduleOp make_op(ScheduleOpKind kind, int h, const char *op_name, int stg = -1) const {
        RecordedScheduleOp op;
        op.pass = ScheduleOpPass::Staging;
        op.kind = kind;
        op.target_handle = h;
        op.stage_index = stg;
        op.op = op_name;
        return op;
    }

    void begin_block() {
        if (active()) {
            log->push(make_op(ScheduleOpKind::BeginBlock, -1, "begin_block"));
        }
    }

    void end_block() {
        if (active()) {
            log->push(make_op(ScheduleOpKind::EndBlock, -1, "end_block"));
        }
    }

    int declare_in(int src_h,
                   const std::vector<int> &target_hs,
                   std::string preferred_name,
                   std::string args_arr = {}) {
        if (!active() || src_h < 0) {
            return -1;
        }
        const int res_h = log->add_handle(LoggedHandle{
            LoggedHandleKind::InWrapperFunc, -1, -1, std::move(preferred_name), std::move(args_arr)});
        RecordedScheduleOp op = make_op(ScheduleOpKind::DeclareInWrapper, src_h, "in");
        op.result_handle = res_h;
        op.handle_list = target_hs;
        log->push(std::move(op));
        return res_h;
    }
};

// Unified driver that applies Func-level scheduling primitives to `fn` and logs them to `lctx`.
struct WrapperDriver {
    Func &fn;
    int fn_h = -1;
    StagingLogCtx &lctx;

    Stage stage_at(int stg) {
        return stg == 0 ? Stage(fn) : fn.update(stg - 1);
    }

    template<typename Init>
    void push_op(ScheduleOpKind kind, const char *op_name, int stg, Init &&init) {
        if (lctx.active() && fn_h >= 0) {
            RecordedScheduleOp op = lctx.make_op(kind, fn_h, op_name, stg);
            init(op);
            lctx.log->push(std::move(op));
        }
    }

    void store_in(MemoryType mt) {
        fn.store_in(mt);
        push_op(ScheduleOpKind::StoreIn, "store_in", -1, [&](auto &op) { op.mem_type = mt; });
    }

    void compute_root() {
        fn.compute_root();
        push_op(ScheduleOpKind::ComputeRoot, "compute_root", -1, [](auto &) {});
    }

    void anchor_op(ScheduleOpKind kind, const char *op_name, const Func &anchor, int anchor_h,
                   const std::string &anchor_name, const std::string &var) {
        if (kind == ScheduleOpKind::StoreAt) {
            store_at_target(fn, anchor, var);
        } else if (kind == ScheduleOpKind::ComputeAt) {
            compute_at_target(fn, anchor, var);
        } else {
            hoist_storage_target(fn, anchor, var);
        }
        if (var != "__root" && anchor_h < 0) {
            return;
        }
        const bool is_rv = (var != "__root") && is_rvar_on_func(anchor, var);
        if (lctx.active() && !anchor_name.empty() && var != "__root") {
            lctx.log->resolved_rvar_vars[{anchor_name, var}] = is_rv;
        }
        push_op(kind, op_name, -1, [&](auto &op) {
            op.ref_handle = anchor_h;
            op.vars.push_back(LoggedVarRef::named(var, is_rv));
        });
    }

    void store_at(const Func &anchor, int anchor_h, const std::string &anchor_name, const std::string &var) {
        anchor_op(ScheduleOpKind::StoreAt, "store_at", anchor, anchor_h, anchor_name, var);
    }

    void compute_at(const Func &anchor, int anchor_h, const std::string &anchor_name, const std::string &var) {
        anchor_op(ScheduleOpKind::ComputeAt, "compute_at", anchor, anchor_h, anchor_name, var);
    }

    void hoist_storage(const Func &anchor, int anchor_h, const std::string &anchor_name, const std::string &var) {
        anchor_op(ScheduleOpKind::HoistStorage, "hoist_storage", anchor, anchor_h, anchor_name, var);
    }

    void compute_at_var_ref(const Func &anchor, int anchor_h, const std::string &var_name, LoggedVarRef var_ref) {
        fn.compute_at(anchor, Var(var_name));
        if (anchor_h >= 0) {
            push_op(ScheduleOpKind::ComputeAt, "compute_at", -1, [&](auto &op) {
                op.ref_handle = anchor_h;
                op.vars.push_back(std::move(var_ref));
            });
        }
    }

    void align_dim0(int modulus) {
        const auto w_args = fn.args();
        if (!w_args.empty() && modulus > 0) {
            fn.align_storage(w_args[0], modulus);
            push_op(ScheduleOpKind::AlignStorage, "align_storage", -1, [&](auto &op) {
                op.vars.push_back(LoggedVarRef::wrapper_arg(fn_h, 0));
                op.int_val = modulus;
            });
        }
    }

    std::vector<int> apply_bound_extents(const std::vector<BoundExtentSpec> &bes) {
        const auto w_args = fn.args();
        std::vector<int> dim_bounds(w_args.size(), 0);
        for (const BoundExtentSpec &be : bes) {
            if (be.extent < 1) {
                continue;
            }
            const int d = resolve_wrapper_pure_dim(w_args, be.dim_var);
            if (d < 0) {
                continue;
            }
            if (be.storage_only) {
                fn.bound_storage(w_args[static_cast<size_t>(d)], be.extent);
            } else {
                fn.bound_extent(w_args[static_cast<size_t>(d)], be.extent);
            }
            push_op(be.storage_only ? ScheduleOpKind::BoundStorage : ScheduleOpKind::BoundExtent,
                    be.storage_only ? "bound_storage" : "bound_extent", -1, [&](auto &op) {
                        op.vars.push_back(LoggedVarRef::wrapper_arg(fn_h, d));
                        op.int_val = be.extent;
                    });
            dim_bounds[static_cast<size_t>(d)] = be.extent;
        }
        return dim_bounds;
    }

    void bind(int stg, LoopAnnotation ann, VarOrRVar v, LoggedVarRef vr) {
        Stage s = stage_at(stg);
        switch (ann) {
        case LoopAnnotation::Serial:
            return;
        case LoopAnnotation::Vectorize:
            s.vectorize(v);
            break;
        case LoopAnnotation::Parallel:
            s.parallel(v);
            break;
        case LoopAnnotation::Unroll:
            s.unroll(v);
            break;
        case LoopAnnotation::GPUBlock:
            s.gpu_blocks(v);
            break;
        case LoopAnnotation::GPUThread:
            s.gpu_threads(v);
            break;
        case LoopAnnotation::GPULane:
            s.gpu_lanes(v);
            break;
        }
        push_op(ScheduleOpKind::LoopBind, loop_annotation_name(ann), stg, [&](auto &op) {
            op.annotation = ann;
            op.vars.push_back(std::move(vr));
        });
    }

    void compute_with(Func &peer, int peer_h, const std::string &var_name) {
        fn.compute_with(peer, Var(var_name));
        if (peer_h >= 0) {
            push_op(ScheduleOpKind::ComputeWith, "compute_with", -1, [&](auto &op) {
                op.ref_handle = peer_h;
                op.vars.push_back(LoggedVarRef::named(var_name));
            });
        }
    }
};

struct ResolvedWrapperVar {
    VarOrRVar hv{Var()};
    LoggedVarRef lv;
    bool is_rvar = false;
    std::string live_var;
};

// Replays a `StageScheduleSpec` onto `wrap` (pure stage 0 or update `st.stage_index - 1`),
// resolving `"$d"` / `wrap.args()[d]` pure dims and `"$rN"` / initial RVar names onto `lctx`.
void replay_wrapper_stage_plan(Func &wrap,
                               int wrap_h,
                               const StageScheduleSpec &st,
                               const Target &target,
                               StagingLogCtx &lctx) {
    if (st.stage_index < 0 ||
        (st.stage_index == 0 && !wrap.function().has_pure_definition()) ||
        (st.stage_index >= 1 && st.stage_index - 1 >= wrap.num_update_definitions())) {
        return;
    }

    WrapperDriver drv{wrap, wrap_h, lctx};
    Stage stage = drv.stage_at(st.stage_index);
    const std::vector<Var> w_args = wrap.args();

    std::vector<std::string> initial_rvars;
    for (const Dim &dm : stage.get_schedule().dims()) {
        if (dm.is_rvar()) {
            initial_rvars.push_back(short_dim_name(dm.var));
        }
    }
    std::set<std::string> derived_rvars;

    auto find_dim_with_pos = [&](const std::string &vname, int *pos_out) -> const Dim * {
        const auto &dims = stage.get_schedule().dims();
        for (size_t i = 0; i < dims.size(); ++i) {
            if (dim_name_matches(dims[i].var, vname)) {
                if (pos_out != nullptr) {
                    *pos_out = static_cast<int>(i);
                }
                return &dims[i];
            }
        }
        return nullptr;
    };

    auto resolve_var = [&](const std::string &tok) -> std::optional<ResolvedWrapperVar> {
        if (tok.empty()) {
            return std::nullopt;
        }
        if (tok == "__outermost") {
            return ResolvedWrapperVar{VarOrRVar(Var::outermost()),
                                      LoggedVarRef::named("__outermost", false),
                                      false, Var::outermost().name()};
        }
        auto make_rvar = [&](const Dim *dm, int di, const std::string &named_tok) {
            const std::string sname = short_dim_name(dm->var);
            const bool is_init = derived_rvars.count(sname) == 0 &&
                                 std::find(initial_rvars.begin(), initial_rvars.end(), sname) != initial_rvars.end();
            return ResolvedWrapperVar{
                VarOrRVar(RVar(sname)),
                is_init ? LoggedVarRef::stage_dim(wrap_h, st.stage_index, di, true) :
                          LoggedVarRef::named(named_tok, true),
                true, dm->var};
        };
        int r_ord = -1;
        if (tok.size() >= 3 && tok[0] == '$' && tok[1] == 'r' && parse_nonneg_index(tok, 2, &r_ord)) {
            if (r_ord < 0 || static_cast<size_t>(r_ord) >= initial_rvars.size()) {
                return std::nullopt;
            }
            int di = -1;
            const std::string &rv_short = initial_rvars[static_cast<size_t>(r_ord)];
            const Dim *dm = find_dim_with_pos(rv_short, &di);
            return (dm && dm->is_rvar() && !derived_rvars.count(rv_short)) ?
                       std::optional<ResolvedWrapperVar>(make_rvar(dm, di, rv_short)) :
                       std::nullopt;
        }
        if (const int p_idx = resolve_wrapper_pure_dim(w_args, tok); p_idx >= 0) {
            const Var &arg_v = w_args[static_cast<size_t>(p_idx)];
            if (const Dim *dm = find_dim_with_pos(arg_v.name(), nullptr); dm && !dm->is_rvar()) {
                return ResolvedWrapperVar{
                    VarOrRVar(arg_v), LoggedVarRef::wrapper_arg(wrap_h, p_idx), false, dm->var};
            }
            if (tok[0] == '$') {
                return std::nullopt;
            }
        }
        int di = -1;
        const Dim *dm = find_dim_with_pos(tok, &di);
        if (dm == nullptr) {
            return std::nullopt;
        }
        return dm->is_rvar() ?
                   make_rvar(dm, di, tok) :
                   ResolvedWrapperVar{VarOrRVar(Var(tok)), LoggedVarRef::named(tok, false), false, dm->var};
    };

    std::vector<const SplitDirective *> normal_splits;
    std::map<std::string, const SplitDirective *> factored_splits;
    for (const SplitDirective &sp : st.splits) {
        if (sp.old_var.empty() || sp.factor <= 0) {
            continue;
        }
        if (sp.outer_var.empty() && sp.inner_var.empty() && sp.factor >= 2) {
            factored_splits[sp.old_var] = &sp;
        } else if (!sp.outer_var.empty() && !sp.inner_var.empty() && sp.outer_var != sp.inner_var) {
            normal_splits.push_back(&sp);
        }
    }

    auto apply_reorder = [&]() {
        if (st.reorder_vars.size() < 2) {
            return;
        }
        std::vector<VarOrRVar> order;
        std::vector<LoggedVarRef> lorder;
        std::set<std::string> seen;
        for (size_t ri = 0; ri < st.reorder_vars.size(); ++ri) {
            const std::string &vname = st.reorder_vars[ri];
            if (vname == "__outermost" && ri + 1 != st.reorder_vars.size()) {
                continue;
            }
            if (auto rv = resolve_var(vname); rv && seen.insert(rv->live_var).second) {
                order.push_back(rv->hv);
                lorder.push_back(std::move(rv->lv));
            }
        }
        if (order.size() >= 2) {
            stage.reorder(order);
            drv.push_op(ScheduleOpKind::Reorder, "reorder", st.stage_index,
                        [&](auto &op) { op.vars = std::move(lorder); });
        }
    };

    size_t sp_i = 0;
    size_t fu_i = 0;
    bool reordered = false;
    while (sp_i < normal_splits.size() || fu_i < st.fuses.size()) {
        if (sp_i < normal_splits.size()) {
            const SplitDirective &sp = *normal_splits[sp_i];
            if (auto old_rv = resolve_var(sp.old_var)) {
                const bool is_rv = old_rv->is_rvar;
                const TailStrategy tail = sanitize_tail_strategy(sp.tail, is_rv, st.stage_index);
                if (is_rv) {
                    derived_rvars.insert(sp.outer_var);
                    derived_rvars.insert(sp.inner_var);
                }
                const VarOrRVar out_v = is_rv ? VarOrRVar(RVar(sp.outer_var)) : VarOrRVar(Var(sp.outer_var));
                const VarOrRVar in_v = is_rv ? VarOrRVar(RVar(sp.inner_var)) : VarOrRVar(Var(sp.inner_var));
                stage.split(old_rv->hv, out_v, in_v, sp.factor, tail);
                drv.push_op(ScheduleOpKind::Split, "split", st.stage_index, [&](auto &op) {
                    op.vars = {std::move(old_rv->lv), LoggedVarRef::named(sp.outer_var, is_rv),
                               LoggedVarRef::named(sp.inner_var, is_rv)};
                    op.int_val = sp.factor;
                    op.tail = tail;
                });
                ++sp_i;
                continue;
            }
        }
        if (fu_i < st.fuses.size()) {
            if (!reordered &&
                should_reorder_before_fuse(st, [&](const std::string &v) { return resolve_var(v).has_value(); })) {
                apply_reorder();
                reordered = true;
            }
            const FuseDirective &fu = st.fuses[fu_i++];
            if (!fu.var1.empty() && !fu.var2.empty() && !fu.fused_var.empty() && fu.var1 != fu.var2) {
                auto r1 = resolve_var(fu.var1);
                auto r2 = resolve_var(fu.var2);
                if (r1 && r2 && r1->is_rvar == r2->is_rvar) {
                    const bool is_rv = r1->is_rvar;
                    if (is_rv) {
                        derived_rvars.insert(fu.fused_var);
                    }
                    stage.fuse(r1->hv, r2->hv,
                               is_rv ? VarOrRVar(RVar(fu.fused_var)) : VarOrRVar(Var(fu.fused_var)));
                    drv.push_op(ScheduleOpKind::Fuse, "fuse", st.stage_index, [&](auto &op) {
                        op.vars = {std::move(r1->lv), std::move(r2->lv),
                                   LoggedVarRef::named(fu.fused_var, is_rv)};
                    });
                }
            }
            continue;
        }
        ++sp_i;
    }
    if (!reordered) {
        apply_reorder();
    }

    if (st.allow_race_conditions) {
        stage.allow_race_conditions();
        drv.push_op(ScheduleOpKind::AllowRaceConditions, "allow_race_conditions", st.stage_index, [](auto &) {});
    }
    if (st.use_atomic) {
        stage.atomic();
        drv.push_op(ScheduleOpKind::Atomic, "atomic", st.stage_index, [](auto &) {});
    }

    int gpu_block_count = 0;
    int gpu_thread_count = 0;
    for (const LoopBinding &b : st.bindings) {
        auto rv = resolve_var(b.var);
        if (!rv) {
            continue;
        }
        auto fit = factored_splits.find(b.var);
        if (fit != factored_splits.end() &&
            (b.annotation == LoopAnnotation::Unroll || b.annotation == LoopAnnotation::Vectorize)) {
            const SplitDirective &fsp = *fit->second;
            const TailStrategy tail = sanitize_tail_strategy(fsp.tail, rv->is_rvar, st.stage_index);
            const bool is_unroll = (b.annotation == LoopAnnotation::Unroll);
            if (is_unroll) {
                stage.unroll(rv->hv, fsp.factor, tail);
            } else {
                stage.vectorize(rv->hv, fsp.factor, tail);
            }
            drv.push_op(is_unroll ? ScheduleOpKind::UnrollFactored : ScheduleOpKind::VectorizeFactored,
                        is_unroll ? "unroll" : "vectorize", st.stage_index, [&](auto &op) {
                            op.vars.push_back(rv->lv);
                            op.int_val = fsp.factor;
                            op.tail = tail;
                        });
        } else if (b.annotation != LoopAnnotation::Serial) {
            if ((b.annotation == LoopAnnotation::GPUBlock && gpu_block_count >= kMaxGpuLoopDims) ||
                (b.annotation == LoopAnnotation::GPUThread && gpu_thread_count >= kMaxGpuLoopDims)) {
                continue;
            }
            gpu_block_count += (b.annotation == LoopAnnotation::GPUBlock);
            gpu_thread_count += (b.annotation == LoopAnnotation::GPUThread);
            drv.bind(st.stage_index, b.annotation, rv->hv, rv->lv);
        }
        if (b.partition != Partition::Auto) {
            stage.partition(rv->hv, b.partition);
            drv.push_op(ScheduleOpKind::PartitionLoop, "partition", st.stage_index, [&](auto &op) {
                op.partition = b.partition;
                op.vars.push_back(std::move(rv->lv));
            });
        }
    }

    if (!st.target_directives.empty()) {
        const size_t ops_before = lctx.active() ? lctx.log->ops.size() : 0;
        TargetDirectiveRegistry::instance().apply_stage_directives(
            stage, st, target, wrap_h, st.stage_index, lctx.log);
        if (lctx.active()) {
            for (size_t k = ops_before; k < lctx.log->ops.size(); ++k) {
                lctx.log->ops[k].pass = ScheduleOpPass::Staging;
            }
        }
    }
}

// Resolves `consumer_names` (other than `self_name`) to non-extern Func handles, in order.
std::vector<Func> resolve_consumer_targets_from_list(const std::vector<std::string> &consumer_names,
                                                     const std::string &self_name,
                                                     const std::map<std::string, Func> &name_to_func,
                                                     const StagingLogCtx *lctx = nullptr,
                                                     std::vector<int> *target_handles_out = nullptr) {
    std::vector<Func> targets;
    if (target_handles_out != nullptr) {
        target_handles_out->clear();
    }
    for (const std::string &cn : consumer_names) {
        if (cn == self_name) {
            continue;
        }
        auto it = name_to_func.find(cn);
        if (it != name_to_func.end() && !it->second.is_extern()) {
            targets.push_back(it->second);
            if (target_handles_out != nullptr && lctx != nullptr) {
                const int h = lctx->lookup_handle(cn);
                target_handles_out->push_back(h >= 0 ? h : lctx->lookup_handle(it->second.name()));
            }
        }
    }
    return targets;
}

StageScheduleSpec build_register_wrapper_stage_plan(size_t n_args,
                                                    int rvec,
                                                    int unroll_y,
                                                    const std::vector<int> &dim_bounds) {
    StageScheduleSpec st;
    st.stage_index = 0;
    if (n_args == 0) {
        return st;
    }
    const int dim0_bound = !dim_bounds.empty() ? dim_bounds[0] : 0;
    if (rvec >= 2 && (dim0_bound == 0 || dim0_bound >= rvec)) {
        const TailStrategy tail =
            (dim0_bound > 0 && (dim0_bound % rvec) != 0) ? TailStrategy::ShiftInwards : TailStrategy::RoundUp;
        st.splits.push_back({"$0", "pg_vgr_xo", "pg_vgr_xi", rvec, tail, false});
        st.bindings.push_back({"pg_vgr_xi", LoopAnnotation::Vectorize, false});
        st.bindings.push_back({"pg_vgr_xo", LoopAnnotation::Unroll, false});
    } else if (dim0_bound >= 2) {
        st.bindings.push_back({"$0", LoopAnnotation::Unroll, false});
    }
    for (size_t d = 1; d < n_args; ++d) {
        const bool has_be_unroll = (d < dim_bounds.size() && dim_bounds[d] >= 2);
        const bool has_y_unroll = (d == 1 && unroll_y >= 2);
        if (has_be_unroll || has_y_unroll) {
            st.bindings.push_back({"$" + std::to_string(d), LoopAnnotation::Unroll, false});
        }
    }
    return st;
}

StageScheduleSpec synthesize_default_wrapper_stage(const Func &wrap,
                                                   const StagingSpec &vn,
                                                   const std::vector<int> &dim_bounds,
                                                   const Target &target) {
    const size_t n_args = wrap.args().size();
    if (vn.memory_type == MemoryType::Register) {
        const int rvec = (std::max)(1, (std::max)(vn.vec_lanes, vn.reg_vec_lanes));
        const int unroll_y = (std::max)(vn.unroll_outer, vn.reg_unroll_y);
        return build_register_wrapper_stage_plan(n_args, rvec, unroll_y, dim_bounds);
    }

    StageScheduleSpec st;
    st.stage_index = 0;
    const int vec_w = (std::max)(1, vn.vec_lanes);
    if (!target.has_gpu_feature()) {
        if (vec_w >= 2 && n_args >= 1) {
            st.splits.push_back({"$0", "pg_vg_xo", "pg_vg_xi", vec_w, TailStrategy::GuardWithIf, false});
            st.bindings.push_back({"pg_vg_xi", LoopAnnotation::Vectorize, false});
        }
        return st;
    }
    if (n_args == 0) {
        return st;
    }

    const int bx = (std::max)(2, vn.bx);
    const int by = (std::max)(1, vn.by);
    if (n_args == 1) {
        if (vec_w >= 2) {
            st.splits.push_back({"$0", "pg_vg_xo", "pg_vg_xvec", bx * vec_w, TailStrategy::GuardWithIf, false});
            st.splits.push_back({"pg_vg_xvec", "pg_vg_xi", "pg_vg_xv", vec_w, TailStrategy::GuardWithIf, false});
            st.reorder_vars = {"pg_vg_xv", "pg_vg_xo", "pg_vg_xi"};
            st.bindings.push_back({"pg_vg_xv", LoopAnnotation::Vectorize, false});
            if (vn.unroll_outer >= 2) {
                st.splits.push_back({"pg_vg_xo", "", "", vn.unroll_outer, TailStrategy::GuardWithIf, false});
            }
        } else {
            st.splits.push_back({"$0", "pg_vg_xo", "pg_vg_xi", bx, TailStrategy::GuardWithIf, false});
            st.reorder_vars = {"pg_vg_xo", "pg_vg_xi"};
        }
        st.bindings.push_back({"pg_vg_xi", LoopAnnotation::GPUThread, false});
        if (vec_w >= 2 && vn.unroll_outer >= 2) {
            st.bindings.push_back({"pg_vg_xo", LoopAnnotation::Unroll, false});
        }
        return st;
    }

    if (n_args >= 3) {
        std::string cur = "$0";
        if (vec_w >= 2) {
            st.splits.push_back({"$0", "pg_vg_xo", "pg_vg_xv", vec_w, TailStrategy::GuardWithIf, false});
            st.reorder_vars.push_back("pg_vg_xv");
            st.bindings.push_back({"pg_vg_xv", LoopAnnotation::Vectorize, false});
            cur = "pg_vg_xo";
        }
        for (size_t d = 1; d < n_args; ++d) {
            const std::string nf_name = "pg_vg_f" + std::to_string(d);
            st.fuses.push_back({cur, "$" + std::to_string(d), nf_name});
            cur = nf_name;
        }
        st.splits.push_back({cur, "pg_vg_fo", "pg_vg_xi", bx, TailStrategy::GuardWithIf, false});
        if (by >= 2) {
            st.splits.push_back({"pg_vg_fo", "pg_vg_fo2", "pg_vg_yi", by, TailStrategy::GuardWithIf, false});
            st.reorder_vars.insert(st.reorder_vars.end(), {"pg_vg_fo2", "pg_vg_xi", "pg_vg_yi"});
            st.bindings.push_back({"pg_vg_xi", LoopAnnotation::GPUThread, false});
            st.bindings.push_back({"pg_vg_yi", LoopAnnotation::GPUThread, false});
        } else {
            st.reorder_vars.insert(st.reorder_vars.end(), {"pg_vg_fo", "pg_vg_xi"});
            st.bindings.push_back({"pg_vg_xi", LoopAnnotation::GPUThread, false});
        }
        return st;
    }

    const std::string y_thr = (by >= 2) ? "pg_vg_yi" : "$1";
    if (vec_w >= 2) {
        st.splits.push_back({"$0", "pg_vg_xo", "pg_vg_xvec", bx * vec_w, TailStrategy::GuardWithIf, false});
        st.splits.push_back({"pg_vg_xvec", "pg_vg_xi", "pg_vg_xv", vec_w, TailStrategy::ShiftInwards, false});
        st.reorder_vars.push_back("pg_vg_xv");
        st.bindings.push_back({"pg_vg_xv", LoopAnnotation::Vectorize, false});
    } else {
        st.splits.push_back({"$0", "pg_vg_xo", "pg_vg_xi", bx, TailStrategy::GuardWithIf, false});
    }
    if (by >= 2) {
        st.splits.push_back({"$1", "pg_vg_yo", "pg_vg_yi", by, TailStrategy::GuardWithIf, false});
    }
    st.reorder_vars.push_back("pg_vg_xo");
    if (by >= 2) {
        st.reorder_vars.push_back("pg_vg_yo");
    }
    st.reorder_vars.push_back("pg_vg_xi");
    st.reorder_vars.push_back(y_thr);
    st.bindings.push_back({"pg_vg_xi", LoopAnnotation::GPUThread, false});
    st.bindings.push_back({y_thr, LoopAnnotation::GPUThread, false});
    if (vec_w >= 2 && by >= 2 && vn.unroll_outer >= 2) {
        st.splits.push_back({"pg_vg_yo", "", "", vn.unroll_outer, TailStrategy::GuardWithIf, false});
        st.bindings.push_back({"pg_vg_yo", LoopAnnotation::Unroll, false});
    }
    return st;
}

void schedule_wrapper_tiling(Func &wrap,
                             int wrap_h,
                             const StagingSpec &vn,
                             const Target &target,
                             StagingLogCtx &lctx,
                             bool force_apply_bounds = false) {
    WrapperDriver drv{wrap, wrap_h, lctx};
    const size_t n_args = wrap.args().size();
    std::vector<int> dim_bounds(n_args, 0);
    if ((force_apply_bounds || !(vn.stage_loads_in_registers && vn.nested_stagings.empty())) &&
        !vn.bound_extents.empty()) {
        dim_bounds = drv.apply_bound_extents(vn.bound_extents);
        if (vn.memory_type == MemoryType::Register) {
            for (size_t d = 0; d < n_args && d < vn.bound_extents.size(); ++d) {
                if (dim_bounds[d] == 0 && vn.bound_extents[d].extent >= 2) {
                    dim_bounds[d] = vn.bound_extents[d].extent;
                }
            }
        }
    }
    drv.align_dim0(vn.align_modulus);

    if (!vn.wrapper_stages.empty()) {
        for (const StageScheduleSpec &wst : vn.wrapper_stages) {
            replay_wrapper_stage_plan(wrap, wrap_h, wst, target, lctx);
        }
        return;
    }

    const StageScheduleSpec st = synthesize_default_wrapper_stage(wrap, vn, dim_bounds, target);
    replay_wrapper_stage_plan(wrap, wrap_h, st, target, lctx);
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

std::vector<Func> self_wrap_targets(const Func &f,
                                    const StagingSpec &vn,
                                    const std::map<std::string, Func> &name_to_func,
                                    const StagingLogCtx *lctx = nullptr,
                                    std::vector<int> *target_handles_out = nullptr) {
    std::vector<Func> targets =
        resolve_consumer_targets_from_list(vn.consumer_funcs, f.name(), name_to_func, lctx, target_handles_out);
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
                    target_handles_out->push_back(h >= 0 ? h : lctx->lookup_handle(cfn.name()));
                }
            }
        }
    }
    return targets;
}

std::pair<std::string, LoggedVarRef> schedule_self_wrap_root_gpu_scatter(Func &wrap,
                                                                         int wrap_h,
                                                                         const StagingSpec &vn,
                                                                         const Target &target,
                                                                         StagingLogCtx &lctx) {
    const size_t n_args = wrap.args().size();
    const int x_tile = (std::max)(1, vn.scatter_x_tile);
    const int s_dim = vn.scatter_dim;
    const int z_thr = (std::max)(kSelfWrapMinScatterThreads, vn.bx);

    StageScheduleSpec st;
    st.splits = {
        {"$0", "pg_sw_xo", "pg_sw_xi", x_tile, TailStrategy::GuardWithIf, false},
        {"$" + std::to_string(s_dim), "pg_sw_zo", "pg_sw_zi", z_thr, TailStrategy::GuardWithIf, false},
    };
    std::string cur_b = "pg_sw_xo";
    int fuse_idx = 1;
    for (size_t d = 1; d < n_args; ++d) {
        if (static_cast<int>(d) == s_dim || (d + 1 == n_args && n_args >= 4)) {
            continue;
        }
        const std::string nxt_name = "pg_sw_bz_" + std::to_string(fuse_idx++);
        st.fuses.push_back({cur_b, "$" + std::to_string(d), nxt_name});
        cur_b = nxt_name;
    }
    st.reorder_vars = {"pg_sw_xi", "pg_sw_zi", "pg_sw_zo"};
    if (n_args >= 4 && s_dim != static_cast<int>(n_args) - 1) {
        st.reorder_vars.push_back("$" + std::to_string(n_args - 1));
    }
    st.reorder_vars.push_back(cur_b);
    st.bindings = {
        {"pg_sw_xi", LoopAnnotation::GPUThread, false},
        {"pg_sw_zi", LoopAnnotation::GPUThread, false},
        {cur_b, LoopAnnotation::GPUBlock, false},
    };
    replay_wrapper_stage_plan(wrap, wrap_h, st, target, lctx);
    return {cur_b, LoggedVarRef::named(cur_b)};
}

std::pair<std::string, LoggedVarRef> schedule_self_wrap_root_gpu(Func &wrap,
                                                                 int wrap_h,
                                                                 const StagingSpec &vn,
                                                                 const Target &target,
                                                                 StagingLogCtx &lctx) {
    const std::vector<Var> w_args = wrap.args();
    const size_t n_args = w_args.size();
    const int vec_w = (std::max)(1, vn.vec_lanes);
    const int threads = (std::max)(kSelfWrapMinGpuThreads, vn.bx);
    const bool one_dim = n_args == 1;

    StageScheduleSpec st;
    if (vec_w >= 2) {
        st.splits = {
            {"$0", "pg_sw_xo", "pg_sw_xvec", threads * vec_w, TailStrategy::GuardWithIf, false},
            {"pg_sw_xvec", "pg_sw_xi", "pg_sw_xv", vec_w, TailStrategy::GuardWithIf, false},
        };
        st.reorder_vars = one_dim ? std::vector<std::string>{"pg_sw_xv", "pg_sw_xi", "pg_sw_xo"} :
                                    std::vector<std::string>{"pg_sw_xv", "pg_sw_xo", "pg_sw_xi"};
        st.bindings.push_back({"pg_sw_xv", LoopAnnotation::Vectorize, false});
    } else {
        st.splits.push_back({"$0", "pg_sw_xo", "pg_sw_xi", threads, TailStrategy::GuardWithIf, false});
        st.reorder_vars = one_dim ? std::vector<std::string>{"pg_sw_xi", "pg_sw_xo"} :
                                    std::vector<std::string>{"pg_sw_xo", "pg_sw_xi"};
    }
    st.bindings.push_back({"pg_sw_xi", LoopAnnotation::GPUThread, false});

    if (one_dim) {
        st.bindings.push_back({"pg_sw_xo", LoopAnnotation::GPUBlock, false});
        replay_wrapper_stage_plan(wrap, wrap_h, st, target, lctx);
        return {"pg_sw_xo", LoggedVarRef::named("pg_sw_xo")};
    }
    if (n_args == 2) {
        st.reorder_vars.push_back("$1");
        st.bindings.push_back({"$1", LoopAnnotation::GPUBlock, false});
        replay_wrapper_stage_plan(wrap, wrap_h, st, target, lctx);
        return {w_args[1].name(), LoggedVarRef::wrapper_arg(wrap_h, 1)};
    }
    std::string cur = "$1";
    for (size_t d = 2; d < n_args; ++d) {
        const std::string nxt_name = "pg_sw_bz_" + std::to_string(d);
        st.fuses.push_back({cur, "$" + std::to_string(d), nxt_name});
        cur = nxt_name;
    }
    st.reorder_vars.push_back(cur);
    st.bindings.push_back({cur, LoopAnnotation::GPUBlock, false});
    replay_wrapper_stage_plan(wrap, wrap_h, st, target, lctx);
    return {cur, LoggedVarRef::named(cur)};
}

std::pair<std::string, LoggedVarRef> schedule_self_wrap_root_cpu(Func &wrap,
                                                                 int wrap_h,
                                                                 const StagingSpec &vn,
                                                                 const Target &target,
                                                                 StagingLogCtx &lctx) {
    const std::vector<Var> w_args = wrap.args();
    const int vec_w = (std::max)(1, vn.vec_lanes);
    if (vec_w >= 2) {
        StageScheduleSpec sv;
        sv.splits.push_back({"$0", "pg_sw_xo", "pg_sw_xi", vec_w, TailStrategy::GuardWithIf, false});
        sv.bindings.push_back({"pg_sw_xi", LoopAnnotation::Vectorize, false});
        replay_wrapper_stage_plan(wrap, wrap_h, sv, target, lctx);
    }

    StageScheduleSpec sp;
    if (w_args.size() >= 2) {
        const int back_idx = static_cast<int>(w_args.size() - 1);
        const std::string back_tok = "$" + std::to_string(back_idx);
        if (const int strip = (std::max)(1, vn.by); strip >= 2) {
            sp.splits.push_back({back_tok, "pg_sw_yo", "pg_sw_yi", strip, TailStrategy::GuardWithIf, false});
            sp.bindings.push_back({"pg_sw_yo", LoopAnnotation::Parallel, false});
            replay_wrapper_stage_plan(wrap, wrap_h, sp, target, lctx);
            return {"pg_sw_yi", LoggedVarRef::named("pg_sw_yi")};
        }
        sp.bindings.push_back({back_tok, LoopAnnotation::Parallel, false});
        replay_wrapper_stage_plan(wrap, wrap_h, sp, target, lctx);
        return {w_args.back().name(), LoggedVarRef::wrapper_arg(wrap_h, back_idx)};
    }
    sp.bindings.push_back({vec_w >= 2 ? "pg_sw_xo" : "$0", LoopAnnotation::Parallel, false});
    replay_wrapper_stage_plan(wrap, wrap_h, sp, target, lctx);
    return vec_w >= 2 ?
               std::make_pair(std::string("pg_sw_xo"), LoggedVarRef::named("pg_sw_xo")) :
               std::make_pair(w_args[0].name(), LoggedVarRef::wrapper_arg(wrap_h, 0));
}

void apply_self_wrap_root_gpu_tile(Func &f,
                                   int f_h,
                                   Func &wrap,
                                   int wrap_h,
                                   const Func &anchor,
                                   int anchor_h,
                                   const StagingSpec &vn,
                                   const Target &target,
                                   StagingLogCtx &lctx) {
    const size_t n_args = wrap.args().size();
    if (n_args < 2) {
        return;
    }
    const int tn = (std::max)(1, vn.bx);
    const int tm = (std::max)(1, vn.by);
    const int tiles_n = (std::max)(1, vn.reg_unroll_x);
    const int warps = (std::max)(1, vn.unroll_outer);

    WrapperDriver wdrv{wrap, wrap_h, lctx};
    wdrv.compute_at(anchor, anchor_h, vn.anchor_func, vn.compute_at_var);
    wdrv.store_in(MemoryType::GPUShared);

    StageScheduleSpec st;
    st.stage_index = 0;
    st.splits = {
        {"$0", "pg_tw_xt", "pg_tw_xi", tn * tiles_n, TailStrategy::ShiftInwards, false},
        {"pg_tw_xi", "pg_tw_rxo", "pg_tw_mmxi", tn, TailStrategy::ShiftInwards, false},
        {"$1", "pg_tw_ryo", "pg_tw_mmyi", tm, TailStrategy::ShiftInwards, false},
    };
    st.reorder_vars = {"pg_tw_mmxi", "pg_tw_mmyi", "pg_tw_rxo", "pg_tw_ryo", "pg_tw_xt"};
    for (size_t d = 2; d < n_args; ++d) {
        st.reorder_vars.push_back("$" + std::to_string(d));
    }
    st.bindings = {
        {"pg_tw_rxo", LoopAnnotation::Unroll, false},
        {"pg_tw_ryo", LoopAnnotation::Unroll, false},
        {"pg_tw_mmxi", LoopAnnotation::Vectorize, false},
        {"pg_tw_mmyi", LoopAnnotation::Vectorize, false},
    };
    if (warps > 1) {
        st.bindings.push_back({"pg_tw_xt", LoopAnnotation::GPUThread, false});
    }
    replay_wrapper_stage_plan(wrap, wrap_h, st, target, lctx);

    WrapperDriver fdrv{f, f_h, lctx};
    fdrv.store_in(MemoryType::Tile);
    fdrv.compute_at(wrap, wrap_h, {}, "pg_tw_xt");
    fdrv.bind(0, LoopAnnotation::Unroll, Var("pg_rxo"), LoggedVarRef::named("pg_rxo"));
    fdrv.bind(0, LoopAnnotation::Unroll, Var("pg_ryo"), LoggedVarRef::named("pg_ryo"));
    if (f.num_update_definitions() > 0) {
        fdrv.bind(1, LoopAnnotation::Unroll, Var("pg_uxo"), LoggedVarRef::named("pg_uxo"));
        fdrv.bind(1, LoopAnnotation::Unroll, Var("pg_uyo"), LoggedVarRef::named("pg_uyo"));
    }
}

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
        return;
    }

    Func wrap = (targets.size() == 1) ? f.in(targets[0]) : f.in(targets);
    lctx.begin_block();
    const int wrap_h = lctx.declare_in(f_h, target_hs, "pg_sw", "pg_swa");
    if (target.has_gpu_feature() && vn.memory_type == MemoryType::Tile &&
        !vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
        auto anchor_it = name_to_func.find(vn.anchor_func);
        if (anchor_it != name_to_func.end() && !anchor_it->second.is_extern()) {
            const int anchor_h = lctx.lookup_handle(vn.anchor_func);
            apply_self_wrap_root_gpu_tile(f, f_h, wrap, wrap_h, anchor_it->second, anchor_h, vn, target, lctx);
            lctx.end_block();
            return;
        }
    }

    WrapperDriver wdrv{wrap, wrap_h, lctx};
    wdrv.compute_root();
    const bool is_gpu = target.has_gpu_feature();
    const MemoryType mt =
        vn.memory_type != MemoryType::Auto ? vn.memory_type : (is_gpu ? MemoryType::GPUShared : MemoryType::Stack);
    WrapperDriver fdrv{f, f_h, lctx};
    if (!vn.wrapper_stages.empty()) {
        for (const StageScheduleSpec &wst : vn.wrapper_stages) {
            replay_wrapper_stage_plan(wrap, wrap_h, wst, target, lctx);
        }
        fdrv.store_in(mt);
        if (!vn.compute_at_var.empty()) {
            fdrv.compute_at(wrap, wrap_h, {}, vn.compute_at_var);
        }
    } else {
        const size_t n_args = wrap.args().size();
        auto [anchor_var, anchor_ref] =
            !is_gpu ?
                schedule_self_wrap_root_cpu(wrap, wrap_h, vn, target, lctx) :
                ((vn.scatter_dim >= 2 && static_cast<size_t>(vn.scatter_dim) < n_args && n_args >= 3) ?
                     schedule_self_wrap_root_gpu_scatter(wrap, wrap_h, vn, target, lctx) :
                     schedule_self_wrap_root_gpu(wrap, wrap_h, vn, target, lctx));
        fdrv.store_in(mt);
        fdrv.compute_at_var_ref(wrap, wrap_h, anchor_var, std::move(anchor_ref));
    }
    make_loops_serial(f, is_gpu ? ForType::GPUBlock : ForType::Parallel);
    lctx.end_block();
}

void place_wrapper(Func &w,
                   int w_h,
                   const Func &anchor,
                   int anchor_h,
                   const std::string &anchor_name,
                   const StagingSpec &vn,
                   bool allow_hoist,
                   StagingLogCtx &lctx) {
    WrapperDriver drv{w, w_h, lctx};
    if (vn.memory_type != MemoryType::Auto) {
        drv.store_in(vn.memory_type);
    }
    if (!vn.store_at_var.empty()) {
        drv.store_at(anchor, anchor_h, anchor_name, vn.store_at_var);
    }
    drv.compute_at(anchor, anchor_h, anchor_name, vn.compute_at_var);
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
            drv.hoist_storage(anchor, anchor_h, anchor_name, hoist_v);
        }
    }
}

void apply_wrap_edge_impl(Func &src,
                          int src_h,
                          const std::string &src_name,
                          const StagingSpec &vn,
                          const std::string &inherited_anchor,
                          const std::vector<std::string> &inherited_consumers,
                          const std::map<std::string, Func> &name_to_func,
                          const Target &target,
                          StagingLogCtx &lctx,
                          int hop_depth);

// Synthesizes the canonical second-hop child `StagingSpec` for `vn.stage_loads_in_registers`
// when `vn.nested_stagings` is empty, delegating to the unified recursive `apply_wrap_edge_impl`.
StagingSpec build_legacy_register_child_staging(const StagingSpec &vn,
                                                size_t n_args,
                                                const std::string &cons_name,
                                                const Target &target) {
    StagingSpec child;
    child.kind = StagingKind::WrapEdge;
    child.consumer_funcs = {cons_name};
    child.anchor_func = cons_name;
    child.compute_at_var = vn.reg_compute_at_var;
    const int rvec = (std::max)(1, vn.reg_vec_lanes);

    if (!target.has_gpu_feature()) {
        child.memory_type = MemoryType::Stack;
        StageScheduleSpec rst;
        if (n_args >= 1 && rvec >= 2) {
            rst.splits.push_back({"$0", "pg_vgr_xo", "pg_vgr_xi", rvec, TailStrategy::RoundUp, false});
            rst.bindings.push_back({"pg_vgr_xi", LoopAnnotation::Vectorize, false});
        }
        if (n_args >= 2 && vn.reg_unroll_y >= 2) {
            rst.splits.push_back({"$1", "", "", vn.reg_unroll_y, TailStrategy::GuardWithIf, false});
            rst.bindings.push_back({"$1", LoopAnnotation::Unroll, false});
        }
        child.wrapper_stages.push_back(std::move(rst));
        return child;
    }

    if (n_args == 0) {
        child.wrapper_stages.push_back(StageScheduleSpec{});
        return child;
    }

    child.memory_type = MemoryType::Register;
    child.reg_vec_lanes = rvec;
    child.reg_unroll_y = vn.reg_unroll_y;
    for (size_t d = 0; d < n_args; ++d) {
        const int ext =
            (d < vn.bound_extents.size() && vn.bound_extents[d].extent >= 1) ?
                vn.bound_extents[d].extent :
                (d == 0 ? rvec * (std::max)(1, vn.reg_unroll_x) :
                          (d == 1 ? (std::max)(1, vn.reg_unroll_y) : 1));
        const bool storage_only =
            d < vn.bound_extents.size() && vn.bound_extents[d].extent >= 1 && vn.bound_extents[d].storage_only;
        if (!vn.bound_extents.empty() || d == 0 || (d == 1 && ext >= 2)) {
            child.bound_extents.push_back(BoundExtentSpec{"$" + std::to_string(d), ext, storage_only});
        }
    }
    return child;
}

void apply_nested_stagings(Func &wrap,
                           int wrap_h,
                           const StagingSpec &vn,
                           const std::string &eff_anchor,
                           const std::vector<std::string> &effective_consumers,
                           const std::vector<Func> &resolved_targets,
                           const std::map<std::string, Func> &name_to_func,
                           const Target &target,
                           StagingLogCtx &lctx,
                           int hop_depth) {
    if (!vn.nested_stagings.empty()) {
        for (const StagingSpec &child : vn.nested_stagings) {
            if (!staging_applies_to_target(child, target)) {
                continue;
            }
            apply_wrap_edge_impl(wrap, wrap_h, wrap.name(), child, eff_anchor, effective_consumers,
                                 name_to_func, target, lctx, hop_depth + 1);
        }
        return;
    }
    if (vn.kind == StagingKind::WrapEdge && vn.stage_loads_in_registers &&
        !vn.reg_compute_at_var.empty() && resolved_targets.size() == 1) {
        const std::string cons_name = !effective_consumers.empty() ? effective_consumers[0] : eff_anchor;
        const StagingSpec reg_child =
            build_legacy_register_child_staging(vn, wrap.args().size(), cons_name, target);
        apply_wrap_edge_impl(wrap, wrap_h, wrap.name(), reg_child, eff_anchor, {cons_name},
                             name_to_func, target, lctx, hop_depth + 1);
    }
}

void apply_wrap_edge_impl(Func &src,
                          int src_h,
                          const std::string &src_name,
                          const StagingSpec &vn,
                          const std::string &inherited_anchor,
                          const std::vector<std::string> &inherited_consumers,
                          const std::map<std::string, Func> &name_to_func,
                          const Target &target,
                          StagingLogCtx &lctx,
                          int hop_depth) {
    const std::string eff_anchor =
        !vn.effective_anchor_func().empty() ? vn.effective_anchor_func() : inherited_anchor;
    if (eff_anchor.empty() || vn.compute_at_var.empty()) {
        return;
    }
    auto anchor_it = name_to_func.find(eff_anchor);
    if (anchor_it == name_to_func.end() || anchor_it->second.is_extern()) {
        return;
    }
    const int anchor_h = lctx.lookup_handle(eff_anchor);
    const std::vector<std::string> &effective_consumers =
        !vn.consumer_funcs.empty() ? vn.consumer_funcs : inherited_consumers;
    std::vector<int> target_hs;
    const std::vector<Func> targets =
        resolve_consumer_targets_from_list(effective_consumers, src_name, name_to_func, &lctx, &target_hs);
    if (!effective_consumers.empty() && targets.empty()) {
        return;
    }

    const bool is_direct_reg =
        hop_depth == 0 && vn.memory_type == MemoryType::Register && vn.stage_loads_in_registers &&
        vn.wrapper_stages.empty() && vn.nested_stagings.empty() &&
        (targets.size() == 1 || effective_consumers.empty());
    if (is_direct_reg) {
        Func reg_w = targets.empty() ? src.in() : src.in(targets[0]);
        lctx.begin_block();
        const std::vector<int> in_hs = targets.empty() ? std::vector<int>{} : std::vector<int>{target_hs[0]};
        const int reg_h = lctx.declare_in(src_h, in_hs, "pg_vgr", "pg_rva");
        const std::string &reg_var =
            vn.reg_compute_at_var.empty() ? vn.compute_at_var : vn.reg_compute_at_var;
        WrapperDriver reg_drv{reg_w, reg_h, lctx};
        reg_drv.compute_at(anchor_it->second, anchor_h, eff_anchor, reg_var);
        if (target.has_gpu_feature() && !reg_w.args().empty()) {
            reg_drv.store_in(MemoryType::Register);
            StagingSpec reg_vn = vn;
            reg_vn.align_modulus = 0;
            reg_vn.vec_lanes = 1;
            reg_vn.unroll_outer = 1;
            schedule_wrapper_tiling(reg_w, reg_h, reg_vn, target, lctx, /*force_apply_bounds=*/true);
        }
        lctx.end_block();
        return;
    }

    Func wrap = targets.empty() ?
                    src.in() :
                    (targets.size() == 1 ? src.in(targets[0]) : src.in(targets));
    lctx.begin_block();
    const std::string w_pref =
        hop_depth == 0 ? "pg_vw" : (hop_depth == 1 ? "pg_vgr" : ("pg_vw_" + std::to_string(hop_depth)));
    const std::string w_args_arr =
        hop_depth == 0 ? "pg_va" : (hop_depth == 1 ? "pg_rva" : ("pg_va_" + std::to_string(hop_depth)));
    const int wrap_h = lctx.declare_in(src_h, target_hs, w_pref, w_args_arr);
    place_wrapper(wrap, wrap_h, anchor_it->second, anchor_h, eff_anchor, vn,
                  /*allow_hoist=*/!target.has_gpu_feature(), lctx);
    schedule_wrapper_tiling(wrap, wrap_h, vn, target, lctx);

    if (!vn.compute_with_peer_func.empty() && vn.compute_with_peer_func != src_name &&
        targets.size() == 1 && !wrap.args().empty()) {
        auto peer_it = name_to_func.find(vn.compute_with_peer_func);
        if (peer_it != name_to_func.end() && !peer_it->second.is_extern()) {
            Func peer_fn = peer_it->second;
            Func peer_wrap = peer_fn.in(targets[0]);
            const int peer_fn_h = lctx.lookup_handle(vn.compute_with_peer_func);
            lctx.begin_block();
            const int peer_w_h = lctx.declare_in(peer_fn_h, {target_hs[0]}, "pg_peer_vw", "");
            WrapperDriver{wrap, wrap_h, lctx}.compute_with(peer_wrap, peer_w_h, "pg_vg_xi");
            lctx.end_block();
        }
    }

    apply_nested_stagings(wrap, wrap_h, vn, eff_anchor, effective_consumers, targets,
                          name_to_func, target, lctx, hop_depth);
    lctx.end_block();
}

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
    auto anchor_it = name_to_func.find(eff_anchor);
    if (anchor_it == name_to_func.end() || anchor_it->second.is_extern()) {
        return;
    }
    const int anchor_h = lctx.lookup_handle(eff_anchor);
    lctx.begin_block();
    place_wrapper(cl, cl_h, anchor_it->second, anchor_h, eff_anchor, vn, /*allow_hoist=*/true, lctx);
    schedule_wrapper_tiling(cl, cl_h, vn, target, lctx);
    apply_nested_stagings(cl, cl_h, vn, eff_anchor, vn.consumer_funcs, {}, name_to_func, target, lctx, 0);
    lctx.end_block();
}

void apply_factor_reduction(Func &intm,
                            int intm_h,
                            const StagingSpec &vn,
                            const std::map<std::string, Func> &name_to_func,
                            const Target &target,
                            StagingLogCtx &lctx) {
    WrapperDriver drv{intm, intm_h, lctx};
    if (vn.memory_type != MemoryType::Auto) {
        drv.store_in(vn.memory_type);
    }
    if (!vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
        auto anchor_it = name_to_func.find(vn.anchor_func);
        if (anchor_it != name_to_func.end() && !anchor_it->second.is_extern()) {
            const int anchor_h = lctx.lookup_handle(vn.anchor_func);
            if (!vn.store_at_var.empty()) {
                drv.store_at(anchor_it->second, anchor_h, vn.anchor_func, vn.store_at_var);
            }
            drv.compute_at(anchor_it->second, anchor_h, vn.anchor_func, vn.compute_at_var);
        }
    }
    drv.align_dim0(vn.align_modulus);

    if (!vn.wrapper_stages.empty()) {
        for (const StageScheduleSpec &wst : vn.wrapper_stages) {
            replay_wrapper_stage_plan(intm, intm_h, wst, target, lctx);
        }
        return;
    }

    if (vn.anchor_func.empty() && target.has_gpu_feature() && vn.bx >= 2 && !intm.args().empty()) {
        const int helper_idx = static_cast<int>(intm.args().size()) - 1;
        const int b_thr = std::clamp(vn.bx, 2, 32);
        const int max_extra_blk = (std::min)(helper_idx, kMaxGpuLoopDims - 1);
        const std::string h_tok = "$" + std::to_string(helper_idx);

        auto build_rf_stage = [&](int stg, bool need_reorder) {
            StageScheduleSpec st;
            st.stage_index = stg;
            st.splits.push_back({h_tok, "pg_rf_bo", "pg_rf_ti", b_thr, TailStrategy::GuardWithIf, false});
            if (need_reorder) {
                if (stg == 1) {
                    size_t r_cnt = 0;
                    for (const Dim &dm : intm.update(0).get_schedule().dims()) {
                        if (dm.is_rvar()) {
                            st.reorder_vars.push_back("$r" + std::to_string(r_cnt++));
                        }
                    }
                }
                for (int d = max_extra_blk; d < helper_idx; ++d) {
                    st.reorder_vars.push_back("$" + std::to_string(d));
                }
                st.reorder_vars.push_back("pg_rf_ti");
                st.reorder_vars.push_back("pg_rf_bo");
                for (int d = 0; d < max_extra_blk; ++d) {
                    st.reorder_vars.push_back("$" + std::to_string(d));
                }
            }
            st.bindings.push_back({"pg_rf_bo", LoopAnnotation::GPUBlock, false});
            st.bindings.push_back({"pg_rf_ti", LoopAnnotation::GPUThread, false});
            for (int d = 0; d < max_extra_blk; ++d) {
                st.bindings.push_back({"$" + std::to_string(d), LoopAnnotation::GPUBlock, false});
            }
            return st;
        };

        replay_wrapper_stage_plan(intm, intm_h, build_rf_stage(0, max_extra_blk > 0), target, lctx);
        if (intm.num_update_definitions() > 0) {
            replay_wrapper_stage_plan(intm, intm_h, build_rf_stage(1, helper_idx > max_extra_blk), target, lctx);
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
            Func cl;
            int cl_h = -1;
            if (vn.kind == StagingKind::SplitCone && !vn.compute_at_var.empty()) {
                std::vector<int> target_hs;
                const std::vector<Func> targets = resolve_consumer_targets_from_list(
                    vn.consumer_funcs, spec.func_name, name_to_func, &lctx, &target_hs);
                if (!targets.empty()) {
                    cl = (targets.size() == 1) ? f.clone_in(targets[0]) : f.clone_in(targets);
                    if (exec_log != nullptr && src_h >= 0) {
                        const std::string base =
                            (!spec.func_name.empty() ? spec.func_name : f.name()) + "_vclone";
                        cl_h = exec_log->add_handle(LoggedHandle{
                            LoggedHandleKind::CloneFunc, -1, static_cast<int>(i), base, "pg_va"});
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
                }
            }
            out[i].push_back(std::move(cl));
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
            apply_wrap_edge_impl(f, func_handle, spec.func_name, vn, {}, {}, name_to_func, target, lctx, 0);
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
