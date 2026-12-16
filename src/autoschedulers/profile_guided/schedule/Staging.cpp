#include "schedule/Staging.h"

#include "schedule/Schedule.h"

#include <algorithm>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

// Resolves `vn.consumer_funcs` (other than `self_name`) to non-extern Func handles, in order.
std::vector<Func> resolve_consumer_targets(const StagingSpec &vn,
                                           const std::string &self_name,
                                           const std::map<std::string, Func> &name_to_func) {
    std::vector<Func> targets;
    for (const std::string &cn : vn.consumer_funcs) {
        if (cn == self_name) {
            continue;
        }
        auto it = name_to_func.find(cn);
        if (it != name_to_func.end() && !it->second.is_extern()) {
            targets.push_back(it->second);
        }
    }
    return targets;
}

// Side effects: Mutates `wrap` schedule in place.
void schedule_wrapper_tiling(Func &wrap,
                             const StagingSpec &vn,
                             const Target &target) {
    const std::vector<Var> w_args = wrap.args();
    if (!w_args.empty() && vn.align_modulus > 0) {
        wrap.align_storage(w_args[0], vn.align_modulus);
    }

    const int vec_w = (std::max)(1, vn.vec_lanes);
    if (!target.has_gpu_feature()) {
        if (vec_w >= 2 && !w_args.empty()) {
            Var pxo("pg_vg_xo"), pxi("pg_vg_xi");
            wrap.split(w_args[0], pxo, pxi, vec_w, TailStrategy::GuardWithIf)
                .vectorize(pxi);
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
            if (vn.unroll_outer >= 2) {
                wrap.unroll(pxo, vn.unroll_outer, TailStrategy::GuardWithIf);
            }
        } else {
            Var pxo("pg_vg_xo"), pxi("pg_vg_xi");
            wrap.split(w_args[0], pxo, pxi, b1, TailStrategy::GuardWithIf)
                .reorder(pxo, pxi)
                .gpu_threads(pxi);
        }
        return;
    }

    if (w_args.size() >= 3) {
        const int bx = (std::max)(2, vn.bx);
        const int by = (std::max)(1, vn.by);
        Var cur = w_args[0];
        Var pv("pg_vg_xv");
        if (vec_w >= 2) {
            Var pxo("pg_vg_xo");
            wrap.split(w_args[0], pxo, pv, vec_w, TailStrategy::GuardWithIf);
            cur = pxo;
        }
        for (size_t d = 1; d < w_args.size(); ++d) {
            Var nf("pg_vg_f" + std::to_string(d));
            wrap.fuse(cur, w_args[d], nf);
            cur = nf;
        }
        Var pfo("pg_vg_fo"), pxi("pg_vg_xi");
        wrap.split(cur, pfo, pxi, bx, TailStrategy::GuardWithIf);
        if (by >= 2) {
            Var pfo2("pg_vg_fo2"), pyi("pg_vg_yi");
            wrap.split(pfo, pfo2, pyi, by, TailStrategy::GuardWithIf);
            if (vec_w >= 2) {
                wrap.reorder(pv, pfo2, pxi, pyi).vectorize(pv).gpu_threads(pxi).gpu_threads(pyi);
            } else {
                wrap.reorder(pfo2, pxi, pyi).gpu_threads(pxi).gpu_threads(pyi);
            }
        } else {
            if (vec_w >= 2) {
                wrap.reorder(pv, pfo, pxi).vectorize(pv).gpu_threads(pxi);
            } else {
                wrap.reorder(pfo, pxi).gpu_threads(pxi);
            }
        }
        return;
    }

    if (w_args.size() == 2) {
        const int bx = (std::max)(2, vn.bx);
        const int by = (std::max)(1, vn.by);
        Var pxo("pg_vg_xo"), pxi("pg_vg_xi"), pyo("pg_vg_yo"), pyi("pg_vg_yi");
        std::vector<VarOrRVar> order;
        if (vec_w >= 2) {
            Var pvec("pg_vg_xvec"), pv("pg_vg_xv");
            wrap.split(w_args[0], pxo, pvec, bx * vec_w, TailStrategy::GuardWithIf)
                .split(pvec, pxi, pv, vec_w, TailStrategy::ShiftInwards);
            if (by >= 2) {
                wrap.split(w_args[1], pyo, pyi, by, TailStrategy::GuardWithIf);
            }
            order.emplace_back(pv);
            for (size_t d = 2; d < w_args.size(); ++d) {
                order.emplace_back(w_args[d]);
            }
            order.emplace_back(pxo);
            if (by >= 2) {
                order.emplace_back(pyo);
            }
            order.emplace_back(pxi);
            order.emplace_back(by >= 2 ? pyi : w_args[1]);
            wrap.reorder(order).vectorize(pv).gpu_threads(pxi).gpu_threads(by >= 2 ? pyi : w_args[1]);
            if (by >= 2 && vn.unroll_outer >= 2) {
                wrap.unroll(pyo, vn.unroll_outer, TailStrategy::GuardWithIf);
            }
        } else {
            wrap.split(w_args[0], pxo, pxi, bx, TailStrategy::GuardWithIf);
            if (by >= 2) {
                wrap.split(w_args[1], pyo, pyi, by, TailStrategy::GuardWithIf);
            }
            for (size_t d = 2; d < w_args.size(); ++d) {
                order.emplace_back(w_args[d]);
            }
            order.emplace_back(pxo);
            if (by >= 2) {
                order.emplace_back(pyo);
            }
            order.emplace_back(pxi);
            order.emplace_back(by >= 2 ? pyi : w_args[1]);
            wrap.reorder(order).gpu_threads(pxi).gpu_threads(by >= 2 ? pyi : w_args[1]);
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
                                    const std::map<std::string, Func> &name_to_func) {
    std::vector<Func> targets = resolve_consumer_targets(vn, f.name(), name_to_func);
    if (targets.empty()) {
        for (const auto &[cname, cfn] : name_to_func) {
            if (cname == f.name() || cfn.is_extern() || !cfn.function().get_contents().defined()) {
                continue;
            }
            const auto calls = find_direct_calls(cfn.function());
            if (calls.count(f.name()) > 0) {
                targets.push_back(cfn);
            }
        }
    }
    return targets;
}

// Spatially-pure multi-D scatter (`histogram(x, y, zi, c)`); `vn.scatter_dim` holds the scatter
// dim and `vn.scatter_x_tile` the `x` tile. `x` and the scatter dim (by `vn.bx`) are split into
// `GPUThread`s so `wrap` flushes contiguous `x` vectors while `f` executes shared-memory atomics
// at `wrap`'s fused block loop `pg_sw_bz`.
void apply_self_wrap_root_gpu_scatter(Func &f, Func &wrap, const StagingSpec &vn) {
    const std::vector<Var> w_args = wrap.args();
    const int x_tile = (std::max)(1, vn.scatter_x_tile);
    const int s_dim = vn.scatter_dim;
    const int z_thr = (std::max)(kSelfWrapMinScatterThreads, vn.bx);
    Var wxo("pg_sw_xo"), wxi("pg_sw_xi"), wzo("pg_sw_zo"), wzi("pg_sw_zi");
    wrap.split(w_args[0], wxo, wxi, x_tile, TailStrategy::GuardWithIf)
        .split(w_args[s_dim], wzo, wzi, z_thr, TailStrategy::GuardWithIf);
    std::vector<Var> blk_vars = {wxo};
    for (size_t d = 1; d < w_args.size(); ++d) {
        if (static_cast<int>(d) == s_dim) {
            continue;
        }
        if (d + 1 == w_args.size() && w_args.size() >= 4) {
            continue;  // Keep trailing channel loop inside `pg_sw_bz`
        }
        blk_vars.push_back(w_args[d]);
    }
    Var cur_b = blk_vars[0];
    for (size_t k = 1; k < blk_vars.size(); ++k) {
        Var nxt("pg_sw_bz_" + std::to_string(k));
        wrap.fuse(cur_b, blk_vars[k], nxt);
        cur_b = nxt;
    }
    std::vector<VarOrRVar> word = {wxi, wzi, wzo};
    if (w_args.size() >= 4 && s_dim != static_cast<int>(w_args.size()) - 1) {
        word.emplace_back(w_args.back());
    }
    word.emplace_back(cur_b);
    wrap.reorder(word).gpu_threads(wxi).gpu_threads(wzi).gpu_blocks(cur_b);
    f.store_in(vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::GPUShared)
        .compute_at(wrap, cur_b);
    make_loops_serial(f, ForType::GPUBlock);
}

// GPU `SelfWrapRoot`: `wrap` runs `x` across a block's threads and the remaining dims across
// blocks; `f` is computed per block in shared memory.
void apply_self_wrap_root_gpu(Func &f, Func &wrap, const StagingSpec &vn) {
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
        std::vector<VarOrRVar> word = one_dim ? std::vector<VarOrRVar>{wxv, wxi, wxo} :
                                                std::vector<VarOrRVar>{wxv, wxo, wxi};
        for (size_t d = 1; d < w_args.size(); ++d) {
            word.emplace_back(w_args[d]);
        }
        wrap.reorder(word).vectorize(wxv).gpu_threads(wxi);
    } else {
        wrap.split(w_args[0], wxo, wxi, threads, TailStrategy::GuardWithIf);
        std::vector<VarOrRVar> word = one_dim ? std::vector<VarOrRVar>{wxi, wxo} :
                                                std::vector<VarOrRVar>{wxo, wxi};
        for (size_t d = 1; d < w_args.size(); ++d) {
            word.emplace_back(w_args[d]);
        }
        wrap.reorder(word).gpu_threads(wxi);
    }

    std::string blk_anchor_var;
    if (w_args.size() == 1) {
        wrap.gpu_blocks(wxo);
        blk_anchor_var = wxo.name();
    } else if (w_args.size() == 2) {
        wrap.gpu_blocks(w_args[1]);
        blk_anchor_var = w_args[1].name();
    } else {
        Var cur = w_args[1];
        for (size_t d = 2; d < w_args.size(); ++d) {
            Var nxt("pg_sw_bz_" + std::to_string(d));
            wrap.fuse(cur, w_args[d], nxt);
            cur = nxt;
        }
        wrap.gpu_blocks(cur);
        blk_anchor_var = cur.name();
    }

    if (vn.memory_type != MemoryType::Auto) {
        f.store_in(vn.memory_type);
    } else {
        f.store_in(MemoryType::GPUShared);
    }
    f.compute_at(wrap, Var(blk_anchor_var));
    make_loops_serial(f, ForType::GPUBlock);
}

// CPU `SelfWrapRoot`: `wrap` is vectorized along `x` and parallel over its outermost dim; `f` is
// computed per parallel iteration on the stack.
void apply_self_wrap_root_cpu(Func &f, Func &wrap, const StagingSpec &vn) {
    const std::vector<Var> w_args = wrap.args();
    const int vec_w = (std::max)(1, vn.vec_lanes);
    Var wxo("pg_sw_xo"), wxi("pg_sw_xi");
    if (vec_w >= 2) {
        wrap.split(w_args[0], wxo, wxi, vec_w, TailStrategy::GuardWithIf)
            .vectorize(wxi);
    }
    std::string par_anchor;
    if (w_args.size() >= 2) {
        const int strip = (std::max)(1, vn.by);
        if (strip >= 2) {
            Var wyo("pg_sw_yo"), wyi("pg_sw_yi");
            wrap.split(w_args.back(), wyo, wyi, strip, TailStrategy::GuardWithIf)
                .parallel(wyo);
            par_anchor = wyi.name();
        } else {
            wrap.parallel(w_args.back());
            par_anchor = w_args.back().name();
        }
    } else {
        wrap.parallel(vec_w >= 2 ? wxo : w_args[0]);
        par_anchor = (vec_w >= 2 ? wxo : w_args[0]).name();
    }
    f.store_in(vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::Stack);
    f.compute_at(wrap, Var(par_anchor));
    // 's root-stage .parallel() loops would fork inside wrap's parallel loop and race on
    // the thread-local Stack buffer.
    make_loops_serial(f, ForType::Parallel);
}

void apply_self_wrap_root_gpu_tile(Func &f,
                                   Func &wrap,
                                   const Func &anc,
                                   const StagingSpec &vn) {
    const std::vector<Var> w_args = wrap.args();
    if (w_args.size() < 2) {
        return;
    }
    const int tn = (std::max)(1, vn.bx);
    const int tm = (std::max)(1, vn.by);
    const int tiles_n = (std::max)(1, vn.reg_unroll_x);
    const int warps = (std::max)(1, vn.unroll_outer);
    wrap.compute_at(anc, Var(vn.compute_at_var)).store_in(MemoryType::GPUShared);
    Var s_xt("pg_tw_xt"), s_xi("pg_tw_xi"), s_rxo("pg_tw_rxo"), s_mmxi("pg_tw_mmxi");
    Var s_ryo("pg_tw_ryo"), s_mmyi("pg_tw_mmyi");
    wrap.split(w_args[0], s_xt, s_xi, tn * tiles_n, TailStrategy::ShiftInwards)
        .split(s_xi, s_rxo, s_mmxi, tn, TailStrategy::ShiftInwards)
        .split(w_args[1], s_ryo, s_mmyi, tm, TailStrategy::ShiftInwards);
    std::vector<VarOrRVar> order = {s_mmxi, s_mmyi, s_rxo, s_ryo, s_xt};
    for (size_t d = 2; d < w_args.size(); ++d) {
        order.emplace_back(w_args[d]);
    }
    wrap.reorder(order).unroll(s_rxo).unroll(s_ryo).vectorize(s_mmxi).vectorize(s_mmyi);
    if (warps > 1) {
        wrap.gpu_threads(s_xt);
    }
    f.store_in(MemoryType::Tile).compute_at(wrap, s_xt);
    f.unroll(Var("pg_rxo")).unroll(Var("pg_ryo"));
    if (f.num_update_definitions() > 0) {
        f.update(0).unroll(Var("pg_uxo")).unroll(Var("pg_uyo"));
    }
}

// Applies a `SelfWrapRoot` privatized staging wrapper (`Func w = f.in(); w.compute_root();
// f.store_in(Stack/GPUShared).compute_at(w, outer_var)`), keeping scatter/histogram updates
// inside L1D or `GPUShared` and flushing coalesced vectors once to DRAM.
void apply_self_wrap_root(Func &f,
                          const StagingSpec &vn,
                          const std::map<std::string, Func> &name_to_func,
                          const Target &target) {
    if (f.is_extern() || f.args().empty()) {
        return;
    }
    const std::vector<Func> targets = self_wrap_targets(f, vn, name_to_func);
    if (targets.empty()) {
        // In an isolated subpipeline where `f` itself is the output, `f` must remain `compute_root`.
        return;
    }

    Func wrap = (targets.size() == 1) ? f.in(targets[0]) : f.in(targets);
    if (target.has_gpu_feature() && vn.memory_type == MemoryType::Tile &&
        !vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
        auto anc_it = name_to_func.find(vn.anchor_func);
        if (anc_it != name_to_func.end() && !anc_it->second.is_extern()) {
            apply_self_wrap_root_gpu_tile(f, wrap, anc_it->second, vn);
            return;
        }
    }
    wrap.compute_root();
    const size_t n_args = wrap.args().size();
    if (!target.has_gpu_feature()) {
        apply_self_wrap_root_cpu(f, wrap, vn);
    } else if (vn.scatter_dim >= 2 && static_cast<size_t>(vn.scatter_dim) < n_args && n_args >= 3) {
        apply_self_wrap_root_gpu_scatter(f, wrap, vn);
    } else {
        apply_self_wrap_root_gpu(f, wrap, vn);
    }
}

// Places wrapper or clone `w` at `anchor` per `vn` (`store_in`, `store_at`, `compute_at`, and,
// when `allow_hoist`, a legal `hoist_storage`).
void place_wrapper(Func &w, const Func &anchor, const StagingSpec &vn, bool allow_hoist) {
    if (vn.memory_type != MemoryType::Auto) {
        w.store_in(vn.memory_type);
    }
    if (!vn.store_at_var.empty()) {
        store_at_target(w, anchor, vn.store_at_var);
    }
    compute_at_target(w, anchor, vn.compute_at_var);
    if (allow_hoist && vn.hoist_storage &&
        vn.memory_type != MemoryType::Stack && vn.memory_type != MemoryType::Register) {
        const std::string &hoist_base = vn.store_at_var.empty() ? vn.compute_at_var : vn.store_at_var;
        const std::string hoist_v = resolve_legal_hoist_var(anchor, hoist_base);
        if (!hoist_v.empty() && hoist_v != vn.compute_at_var) {
            hoist_storage_target(w, anchor, hoist_v);
        }
    }
}

// Direct `GPUShared -> Register` wrapper on a producer already placed in `GPUShared`.
void apply_register_wrapper(Func &f,
                            const StagingSpec &vn,
                            const std::vector<Func> &targets,
                            const Func &anchor,
                            const Target &target) {
    Func reg_w = targets.empty() ? f.in() : f.in(targets[0]);
    const std::string &reg_var =
        vn.reg_compute_at_var.empty() ? vn.compute_at_var : vn.reg_compute_at_var;
    compute_at_target(reg_w, anchor, reg_var);
    const auto rw_args = reg_w.args();
    const int rvec = (std::max)(1, vn.reg_vec_lanes);
    if (!target.has_gpu_feature() || rw_args.empty()) {
        return;
    }
    reg_w.store_in(MemoryType::Register);
    int dim0_bound = 0;
    for (const BoundExtentSpec &be : vn.bound_extents) {
        for (size_t d = 0; d < rw_args.size(); ++d) {
            if (rw_args[d].name() == be.dim_var && be.extent >= 1) {
                reg_w.bound_extent(rw_args[d], be.extent);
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
    } else if (!vn.bound_extents.empty() && vn.bound_extents[0].extent >= 2) {
        reg_w.unroll(rw_args[0]);
    }
    for (size_t d = 1; d < rw_args.size(); ++d) {
        const bool has_be_unroll =
            (d < vn.bound_extents.size() && vn.bound_extents[d].extent >= 2);
        const bool has_y_unroll = (d == 1 && vn.reg_unroll_y >= 2);
        if (has_be_unroll || has_y_unroll) {
            reg_w.unroll(rw_args[d]);
        }
    }
}

// Second-level staging of a `WrapEdge` wrapper into registers (GPU) or a stack tile (CPU)
// computed at `consumer`'s `reg_compute_at_var`.
void apply_wrap_edge_register_stage(Func &wrap,
                                    const StagingSpec &vn,
                                    const Func &consumer,
                                    const Target &target) {
    Func reg_w = wrap.in(consumer);
    compute_at_target(reg_w, consumer, vn.reg_compute_at_var);
    const auto rw_args = reg_w.args();
    const int rvec = (std::max)(1, vn.reg_vec_lanes);
    if (!target.has_gpu_feature()) {
        reg_w.store_in(MemoryType::Stack);
        if (!rw_args.empty() && rvec >= 2) {
            Var rxo("pg_vgr_xo"), rxi("pg_vgr_xi");
            reg_w.split(rw_args[0], rxo, rxi, rvec, TailStrategy::RoundUp).vectorize(rxi);
        }
        if (rw_args.size() >= 2 && vn.reg_unroll_y >= 2) {
            reg_w.unroll(rw_args[1], vn.reg_unroll_y, TailStrategy::GuardWithIf);
        }
        return;
    }
    if (rw_args.empty()) {
        return;
    }
    // Two-level GPUShared -> Register staging: pin all N-D extents to compile-time
    // constants and store_in(MemoryType::Register) so Halide lowers to PTX registers
    // without `.local` spills.
    reg_w.store_in(MemoryType::Register);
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
        if (!vn.bound_extents.empty() || d == 0 || (d == 1 && ext >= 2)) {
            reg_w.bound_extent(rw_args[d], ext);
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
    } else if (dim0_bound >= 2) {
        reg_w.unroll(rw_args[0]);
    }
    for (size_t d = 1; d < rw_args.size(); ++d) {
        if (reg_bound_for_dim(d) >= 2) {
            reg_w.unroll(rw_args[d]);
        }
    }
}

// `WrapEdge`: `f.in(consumers)` (or `f.in()`) staged at the anchor consumer's `compute_at_var`.
void apply_wrap_edge(Func &f,
                     const FuncScheduleSpec &spec,
                     const StagingSpec &vn,
                     const std::map<std::string, Func> &name_to_func,
                     const Target &target) {
    const std::string eff_anchor = vn.effective_anchor_func();
    if (eff_anchor.empty() || vn.compute_at_var.empty()) {
        return;
    }
    auto anc_it = name_to_func.find(eff_anchor);
    if (anc_it == name_to_func.end() || anc_it->second.is_extern()) {
        return;
    }
    const std::vector<Func> targets = resolve_consumer_targets(vn, spec.func_name, name_to_func);
    if (!vn.consumer_funcs.empty() && targets.empty()) {
        return;
    }
    if (vn.memory_type == MemoryType::Register && vn.stage_loads_in_registers &&
        (targets.size() == 1 || vn.consumer_funcs.empty())) {
        apply_register_wrapper(f, vn, targets, anc_it->second, target);
        return;
    }
    Func wrap = targets.empty() ?
                    f.in() :
                    (targets.size() == 1 ? f.in(targets[0]) : f.in(targets));
    place_wrapper(wrap, anc_it->second, vn, /*allow_hoist=*/!target.has_gpu_feature());
    schedule_wrapper_tiling(wrap, vn, target);
    if (!vn.compute_with_peer_func.empty() && vn.compute_with_peer_func != spec.func_name &&
        targets.size() == 1 && !wrap.args().empty()) {
        auto peer_it = name_to_func.find(vn.compute_with_peer_func);
        if (peer_it != name_to_func.end() && !peer_it->second.is_extern()) {
            Func peer_fn = peer_it->second;
            Func peer_wrap = peer_fn.in(targets[0]);
            wrap.compute_with(peer_wrap, Var("pg_vg_xi"));
        }
    }
    if (vn.stage_loads_in_registers && !vn.reg_compute_at_var.empty() && targets.size() == 1) {
        apply_wrap_edge_register_stage(wrap, vn, targets[0], target);
    }
}

// `SplitCone`: schedules the pre-split `clone_in` handle `cl` at the anchor consumer.
void apply_split_cone(Func &cl,
                      const StagingSpec &vn,
                      const std::map<std::string, Func> &name_to_func,
                      const Target &target) {
    const std::string eff_anchor = vn.effective_anchor_func();
    if (!cl.defined() || eff_anchor.empty() || vn.compute_at_var.empty()) {
        return;
    }
    auto anc_it = name_to_func.find(eff_anchor);
    if (anc_it == name_to_func.end() || anc_it->second.is_extern()) {
        return;
    }
    place_wrapper(cl, anc_it->second, vn, /*allow_hoist=*/true);
    schedule_wrapper_tiling(cl, vn, target);
}

// `FactorReduction`: overrides placement and storage of the rfactor intermediate `intm`.
void apply_factor_reduction(Func &intm,
                            const StagingSpec &vn,
                            const std::map<std::string, Func> &name_to_func) {
    if (vn.memory_type != MemoryType::Auto) {
        intm.store_in(vn.memory_type);
    }
    if (!vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
        auto anc_it = name_to_func.find(vn.anchor_func);
        if (anc_it != name_to_func.end() && !anc_it->second.is_extern()) {
            if (!vn.store_at_var.empty()) {
                store_at_target(intm, anc_it->second, vn.store_at_var);
            }
            compute_at_target(intm, anc_it->second, vn.compute_at_var);
        }
    }
    if (!intm.args().empty() && vn.align_modulus > 0) {
        intm.align_storage(intm.args()[0], vn.align_modulus);
    }
}

}  // namespace

std::vector<std::vector<Func>> create_clone_handles(
    const std::vector<FuncScheduleSpec> &funcs,
    std::vector<Func> &idx_to_func,
    const std::map<std::string, Func> &name_to_func) {
    std::vector<std::vector<Func>> out(funcs.size());
    for (size_t i = 0; i < funcs.size(); ++i) {
        const FuncScheduleSpec &spec = funcs[i];
        Func &f = idx_to_func[i];
        if (spec.stagings.empty() || f.is_extern()) {
            continue;
        }
        for (const StagingSpec &vn : spec.stagings) {
            if (vn.kind != StagingKind::SplitCone) {
                out[i].emplace_back();
                continue;
            }
            const std::vector<Func> targets = resolve_consumer_targets(vn, spec.func_name, name_to_func);
            if (targets.empty() || vn.compute_at_var.empty()) {
                out[i].emplace_back();
                continue;
            }
            Func cl = (targets.size() == 1) ? f.clone_in(targets[0]) : f.clone_in(targets);
            out[i].push_back(std::move(cl));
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
    const Target &target) {
    if (spec.stagings.empty() || f.is_extern()) {
        return;
    }

    for (size_t vi = 0; vi < spec.stagings.size(); ++vi) {
        const StagingSpec &vn = spec.stagings[vi];
        if (!staging_applies_to_target(vn, target)) {
            continue;
        }

        switch (vn.kind) {
        case StagingKind::SelfWrapRoot:
            apply_self_wrap_root(f, vn, name_to_func, target);
            break;
        case StagingKind::WrapEdge:
            apply_wrap_edge(f, spec, vn, name_to_func, target);
            break;
        case StagingKind::SplitCone:
            if (vi < clone_handles.size()) {
                apply_split_cone(clone_handles[vi], vn, name_to_func, target);
            }
            break;
        case StagingKind::FactorReduction: {
            auto rf_it = rfactor_handles.find(vn.stage_index);
            if (rf_it != rfactor_handles.end() && rf_it->second.defined()) {
                apply_factor_reduction(rf_it->second, vn, name_to_func);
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
