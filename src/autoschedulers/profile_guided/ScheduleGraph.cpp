#include "ScheduleGraph.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

constexpr const char *kVirtJsonLabel = "ScheduleGraph JSON";

const char *virtual_kind_to_str(VirtualNodeKind k) {
    switch (k) {
    case VirtualNodeKind::WrapEdge:
        return "WrapEdge";
    case VirtualNodeKind::SelfWrapRoot:
        return "SelfWrapRoot";
    case VirtualNodeKind::SplitCone:
        return "SplitCone";
    case VirtualNodeKind::FactorReduction:
        return "FactorReduction";
    }
    return "WrapEdge";
}

VirtualNodeKind virtual_kind_from_str(const std::string &s) {
    if (s == "WrapEdge" || s == "0") {
        return VirtualNodeKind::WrapEdge;
    }
    if (s == "SelfWrapRoot" || s == "1") {
        return VirtualNodeKind::SelfWrapRoot;
    }
    if (s == "SplitCone" || s == "2") {
        return VirtualNodeKind::SplitCone;
    }
    if (s == "FactorReduction" || s == "3") {
        return VirtualNodeKind::FactorReduction;
    }
    return VirtualNodeKind::WrapEdge;
}

const char *mem_type_to_str(MemoryType m) {
    switch (m) {
    case MemoryType::Auto:
        return "Auto";
    case MemoryType::Heap:
        return "Heap";
    case MemoryType::Stack:
        return "Stack";
    case MemoryType::Register:
        return "Register";
    case MemoryType::GPUShared:
        return "GPUShared";
    case MemoryType::GPUTexture:
        return "GPUTexture";
    case MemoryType::LockedCache:
        return "LockedCache";
    case MemoryType::VTCM:
        return "VTCM";
    case MemoryType::Tile:
        return "Tile";
    case MemoryType::GPUSharedAsync:
        return "GPUSharedAsync";
    }
    return "Auto";
}

const char *mem_type_to_cpp(MemoryType m) {
    switch (m) {
    case MemoryType::Auto:
        return "MemoryType::Auto";
    case MemoryType::Heap:
        return "MemoryType::Heap";
    case MemoryType::Stack:
        return "MemoryType::Stack";
    case MemoryType::Register:
        return "MemoryType::Register";
    case MemoryType::GPUShared:
        return "MemoryType::GPUShared";
    case MemoryType::GPUTexture:
        return "MemoryType::GPUTexture";
    case MemoryType::LockedCache:
        return "MemoryType::LockedCache";
    case MemoryType::VTCM:
        return "MemoryType::VTCM";
    case MemoryType::Tile:
        return "MemoryType::Tile";
    case MemoryType::GPUSharedAsync:
        return "MemoryType::GPUSharedAsync";
    }
    return "MemoryType::Auto";
}

MemoryType mem_type_from_str(const std::string &s) {
    if (s == "Heap") return MemoryType::Heap;
    if (s == "Stack") return MemoryType::Stack;
    if (s == "Register") return MemoryType::Register;
    if (s == "GPUShared") return MemoryType::GPUShared;
    if (s == "GPUTexture") return MemoryType::GPUTexture;
    if (s == "LockedCache") return MemoryType::LockedCache;
    if (s == "VTCM") return MemoryType::VTCM;
    if (s == "Tile" || s == "AMXTile") return MemoryType::Tile;
    if (s == "GPUSharedAsync") return MemoryType::GPUSharedAsync;
    return MemoryType::Auto;
}

bool dim_matches_short(const std::string &dim_var, const std::string &name) {
    if (dim_var == name) {
        return true;
    }
    return dim_var.size() > name.size() &&
           dim_var[dim_var.size() - name.size() - 1] == '.' &&
           dim_var.compare(dim_var.size() - name.size(), name.size(), name) == 0;
}

bool is_rvar_on_func(const Func &fn, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost" || var_name == "__root") {
        return false;
    }
    if (!fn.is_extern() && fn.function().has_pure_definition()) {
        for (const auto &d : fn.function().definition().schedule().dims()) {
            if (dim_matches_short(d.var, var_name)) {
                return d.is_rvar();
            }
        }
    }
    for (const auto &upd : fn.function().updates()) {
        for (const auto &d : upd.schedule().dims()) {
            if (dim_matches_short(d.var, var_name)) {
                return d.is_rvar();
            }
        }
    }
    return false;
}

void attach_compute_at(Func &f, const Func &anchor, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost") {
        f.compute_at(anchor, Var::outermost());
    } else if (is_rvar_on_func(anchor, var_name)) {
        f.compute_at(anchor, RVar(var_name));
    } else {
        f.compute_at(anchor, Var(var_name));
    }
}

void attach_store_at(Func &f, const Func &anchor, const std::string &var_name) {
    if (var_name == "__root") {
        f.store_root();
    } else if (var_name.empty() || var_name == "__outermost") {
        f.store_at(anchor, Var::outermost());
    } else if (is_rvar_on_func(anchor, var_name)) {
        f.store_at(anchor, RVar(var_name));
    } else {
        f.store_at(anchor, Var(var_name));
    }
}

void attach_hoist_storage(Func &f, const Func &anchor, const std::string &var_name) {
    if (var_name == "__root") {
        f.hoist_storage_root();
    } else if (var_name.empty() || var_name == "__outermost") {
        f.hoist_storage(anchor, Var::outermost());
    } else if (is_rvar_on_func(anchor, var_name)) {
        f.hoist_storage(anchor, RVar(var_name));
    } else {
        f.hoist_storage(anchor, Var(var_name));
    }
}

std::string short_dim_name_sg(const std::string &s) {
    const size_t dot = s.rfind('.');
    return (dot == std::string::npos) ? s : s.substr(dot + 1);
}

std::string sanitize_ident(const std::string &raw,
                           const char *prefix,
                           std::set<std::string> &used) {
    std::string base;
    for (char ch : raw) {
        const unsigned char c = static_cast<unsigned char>(ch);
        base.push_back((std::isalnum(c) || ch == '_') ? ch : '_');
    }
    if (base.empty() || std::isdigit(static_cast<unsigned char>(base[0])) || base[0] == '_') {
        base = std::string(prefix) + "_" + base;
    }
    std::string cand = base;
    int suffix = 1;
    while (used.count(cand) > 0) {
        cand = base + "_" + std::to_string(suffix++);
    }
    used.insert(cand);
    return cand;
}

// Schedules a cooperative GPU or vectorized CPU wrapper `wrap` using `(bx, by, vec_lanes, align_modulus)`.
// Objective: Coalesces 128-bit/256-bit global->shared/L1 loads across all active threads/lanes.
// Side effects: Mutates `wrap` schedule in place.
void schedule_wrapper_tiling(Func &wrap,
                             const VirtualStageSpec &vn,
                             const Target &target) {
    const std::vector<Var> w_args = wrap.args();
    if (!w_args.empty() && vn.align_modulus > 0) {
        wrap.align_storage(w_args[0], vn.align_modulus);
    }
    for (const BoundExtentSpec &be : vn.bound_extents) {
        for (const Var &wa : w_args) {
            if (wa.name() == be.dim_var && be.extent > 0) {
                wrap.bound_extent(wa, be.extent);
            }
        }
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

    if (w_args.size() >= 2) {
        const int bx = (std::max)(2, vn.bx);
        const int by = (std::max)(1, vn.by);
        Var pxo("pg_vg_xo"), pxi("pg_vg_xi"), pyo("pg_vg_yo"), pyi("pg_vg_yi");
        std::vector<VarOrRVar> order;
        if (vec_w >= 2) {
            Var pvec("pg_vg_xvec"), pv("pg_vg_xv");
            wrap.split(w_args[0], pxo, pvec, bx * vec_w, TailStrategy::GuardWithIf)
                .split(pvec, pxi, pv, vec_w, TailStrategy::GuardWithIf);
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

// Applies a `SelfWrapRoot` privatized staging wrapper (`Func w = f.in(); w.compute_root();
// f.store_in(Stack/GPUShared).compute_at(w, outer_var)`), keeping scatter/histogram updates
// inside L1D or `GPUShared` and flushing coalesced vectors once to DRAM.
void apply_self_wrap_root(Func &f,
                          const VirtualStageSpec &vn,
                          const std::map<std::string, Func> &name_to_func,
                          const Target &target) {
    if (f.is_extern()) {
        return;
    }
    const std::vector<Var> w_args_check = f.args();
    if (w_args_check.empty()) {
        return;
    }

    // Resolve explicit consumer `Func` handles so `f.in(targets)` eagerly substitutes `Call`
    // nodes even on `deep_copy`-cloned pipelines (where `follow_global_wrappers` is false).
    std::vector<Func> targets;
    for (const std::string &cn : vn.consumer_funcs) {
        if (cn == f.name()) {
            continue;
        }
        auto cit = name_to_func.find(cn);
        if (cit != name_to_func.end() && !cit->second.is_extern()) {
            targets.push_back(cit->second);
        }
    }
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
    if (targets.empty()) {
        // In an isolated subpipeline where `f` itself is the output, `f` must remain `compute_root`.
        return;
    }

    Func wrap = (targets.size() == 1) ? f.in(targets[0]) : f.in(targets);
    wrap.compute_root();
    const std::vector<Var> w_args = wrap.args();
    const int vec_w = (std::max)(1, vn.vec_lanes);

    if (target.has_gpu_feature()) {
        if (vn.reg_unroll_x >= 2 && static_cast<size_t>(vn.reg_unroll_x) < w_args.size() &&
            w_args.size() >= 3) {
            // Spatially-pure multi-D scatter (`histogram(x, y, zi, c)`): tile `x` by `x_tile`
            // and `scatter_dim` by `vn.bx` (`16`) as `GPUThread`s so `wrap` flushes contiguous `x`
            // vectors while `f` executes shared-memory atomics at `wrap`'s block loop `pg_sw_bz`.
            const int x_tile = (std::max)(1, vn.reg_unroll_y);
            const int s_dim = vn.reg_unroll_x;
            const int z_thr = (std::max)(8, vn.bx);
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
            return;
        }
        const int threads = (std::max)(16, vn.bx);
        Var wxo("pg_sw_xo"), wxi("pg_sw_xi");
        if (vec_w >= 2) {
            Var wxvec("pg_sw_xvec"), wxv("pg_sw_xv");
            wrap.split(w_args[0], wxo, wxvec, threads * vec_w, TailStrategy::GuardWithIf)
                .split(wxvec, wxi, wxv, vec_w, TailStrategy::GuardWithIf);
            std::vector<VarOrRVar> word = {wxv, wxo, wxi};
            for (size_t d = 1; d < w_args.size(); ++d) {
                word.emplace_back(w_args[d]);
            }
            wrap.reorder(word).vectorize(wxv).gpu_threads(wxi);
        } else {
            wrap.split(w_args[0], wxo, wxi, threads, TailStrategy::GuardWithIf);
            std::vector<VarOrRVar> word = {wxo, wxi};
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
            Var wbz("pg_sw_bz");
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
    } else {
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
        // Clear any outer `.parallel()` bindings placed on `f` when `f` was initially tiled as a root stage
        // so `MemoryType::Stack` inside `wrap`'s parallel loop executes thread-locally without nested fork races.
        if (f.function().has_pure_definition()) {
            for (Dim &d : f.function().definition().schedule().dims()) {
                if (d.for_type == ForType::Parallel) {
                    d.for_type = ForType::Serial;
                }
            }
        }
        for (int u_idx = 0; u_idx < static_cast<int>(f.function().updates().size()); ++u_idx) {
            for (Dim &d : f.function().update(u_idx).schedule().dims()) {
                if (d.for_type == ForType::Parallel) {
                    d.for_type = ForType::Serial;
                }
            }
        }
    }
}

}  // namespace

std::string resolve_legal_hoist_var_on_func(const Func &cons, const std::string &anchor_var) {
    if (anchor_var.empty() || anchor_var == "__outermost" || anchor_var == "__root") {
        return anchor_var;
    }

    auto collect_chain_for_dims = [&](const std::vector<Dim> &dims, std::vector<std::string> *out_chain) -> bool {
        size_t pos = dims.size();
        for (size_t i = 0; i < dims.size(); ++i) {
            if (dim_matches_short(dims[i].var, anchor_var)) {
                pos = i;
                break;
            }
        }
        if (pos == dims.size()) {
            return false;
        }
        out_chain->clear();
        for (size_t p = pos; p < dims.size(); ++p) {
            out_chain->push_back(short_dim_name_sg(dims[p].var));
            if (dims[p].is_parallel()) {
                break;
            }
        }
        return true;
    };

    std::vector<std::vector<std::string>> chains;
    if (!cons.is_extern() && cons.function().has_pure_definition()) {
        std::vector<std::string> ch;
        if (collect_chain_for_dims(cons.function().definition().schedule().dims(), &ch)) {
            chains.push_back(std::move(ch));
        }
    }
    for (const auto &upd : cons.function().updates()) {
        std::vector<std::string> ch;
        if (collect_chain_for_dims(upd.schedule().dims(), &ch)) {
            chains.push_back(std::move(ch));
        }
    }

    if (chains.empty()) {
        return anchor_var;
    }

    const auto &primary = chains.front();
    for (size_t idx = primary.size(); idx > 0; --idx) {
        const std::string &cand = primary[idx - 1];
        bool in_all = true;
        for (size_t k = 1; k < chains.size(); ++k) {
            if (std::find(chains[k].begin(), chains[k].end(), cand) == chains[k].end()) {
                in_all = false;
                break;
            }
        }
        if (in_all) {
            return cand;
        }
    }
    return anchor_var;
}

std::vector<std::vector<Func>> create_virtual_clone_handles(
    const std::vector<FuncScheduleSpec> &funcs,
    std::vector<Func> &idx_to_func,
    const std::map<std::string, Func> &name_to_func) {
    std::vector<std::vector<Func>> out(funcs.size());
    for (size_t i = 0; i < funcs.size(); ++i) {
        const FuncScheduleSpec &spec = funcs[i];
        Func &f = idx_to_func[i];
        if (spec.virtual_nodes.empty() || f.is_extern()) {
            continue;
        }
        for (const VirtualStageSpec &vn : spec.virtual_nodes) {
            if (vn.kind != VirtualNodeKind::SplitCone) {
                out[i].emplace_back();
                continue;
            }
            std::vector<Func> targets;
            for (const std::string &cn : vn.consumer_funcs) {
                if (cn == spec.func_name) {
                    continue;
                }
                auto it = name_to_func.find(cn);
                if (it != name_to_func.end() && !it->second.is_extern()) {
                    targets.push_back(it->second);
                }
            }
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

void apply_virtual_stage_nodes_to_pipeline(
    Func &f,
    const FuncScheduleSpec &spec,
    std::vector<Func> &virtual_clone_handles,
    std::map<int, Func> &rfactor_handles,
    const std::map<std::string, Func> &name_to_func,
    const Target &target) {
    if (spec.virtual_nodes.empty() || f.is_extern()) {
        return;
    }

    std::map<std::string, Func> wrap_edge_handles;
    for (size_t vi = 0; vi < spec.virtual_nodes.size(); ++vi) {
        const VirtualStageSpec &vn = spec.virtual_nodes[vi];
        const bool is_gpu_mem = (vn.memory_type == MemoryType::GPUShared ||
                                 vn.memory_type == MemoryType::GPUSharedAsync);
        if ((is_gpu_mem && !target.has_gpu_feature()) ||
            (vn.memory_type == MemoryType::Stack && target.has_gpu_feature())) {
            continue;
        }

        switch (vn.kind) {
        case VirtualNodeKind::SelfWrapRoot: {
            apply_self_wrap_root(f, vn, name_to_func, target);
            break;
        }

        case VirtualNodeKind::WrapEdge: {
            const std::string eff_anchor = vn.effective_anchor_func();
            if (eff_anchor.empty() || vn.compute_at_var.empty()) {
                break;
            }
            auto anc_it = name_to_func.find(eff_anchor);
            if (anc_it == name_to_func.end() || anc_it->second.is_extern()) {
                break;
            }
            std::vector<Func> targets;
            for (const std::string &cn : vn.consumer_funcs) {
                if (cn == spec.func_name) {
                    continue;
                }
                auto cit = name_to_func.find(cn);
                if (cit != name_to_func.end() && !cit->second.is_extern()) {
                    targets.push_back(cit->second);
                }
            }
            if (!vn.consumer_funcs.empty() && targets.empty()) {
                break;
            }
            if (vn.memory_type == MemoryType::Register && vn.stage_loads_in_registers &&
                (targets.size() == 1 || vn.consumer_funcs.empty())) {
                // Direct `GPUShared -> Register` wrapper on a producer already placed in `GPUShared`.
                Func reg_w = targets.empty() ? f.in() : f.in(targets[0]);
                const std::string &reg_var =
                    vn.reg_compute_at_var.empty() ? vn.compute_at_var : vn.reg_compute_at_var;
                attach_compute_at(reg_w, anc_it->second, reg_var);
                const auto rw_args = reg_w.args();
                const int rvec = (std::max)(1, vn.reg_vec_lanes);
                if (target.has_gpu_feature() && !rw_args.empty()) {
                    reg_w.store_in(MemoryType::Register);
                    for (const BoundExtentSpec &be : vn.bound_extents) {
                        for (const Var &rwa : rw_args) {
                            if (rwa.name() == be.dim_var && be.extent >= 1) {
                                reg_w.bound_extent(rwa, be.extent);
                            }
                        }
                    }
                    if (rvec >= 2) {
                        Var rxo("pg_vgr_xo"), rxi("pg_vgr_xi");
                        reg_w.split(rw_args[0], rxo, rxi, rvec, TailStrategy::RoundUp)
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
                break;
            }
            Func wrap = targets.empty() ?
                            f.in() :
                            (targets.size() == 1 ? f.in(targets[0]) : f.in(targets));
            if (vn.memory_type != MemoryType::Auto) {
                wrap.store_in(vn.memory_type);
            }
            if (!vn.store_at_var.empty()) {
                attach_store_at(wrap, anc_it->second, vn.store_at_var);
            }
            attach_compute_at(wrap, anc_it->second, vn.compute_at_var);
            if (!target.has_gpu_feature() && vn.hoist_storage &&
                vn.memory_type != MemoryType::Stack && vn.memory_type != MemoryType::Register) {
                const std::string &hoist_base = vn.store_at_var.empty() ? vn.compute_at_var : vn.store_at_var;
                const std::string hoist_v = resolve_legal_hoist_var_on_func(anc_it->second, hoist_base);
                if (!hoist_v.empty() && hoist_v != vn.compute_at_var) {
                    attach_hoist_storage(wrap, anc_it->second, hoist_v);
                }
            }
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
            if (targets.size() == 1) {
                wrap_edge_handles[vn.consumer_funcs[0]] = wrap;
            }

            if (vn.stage_loads_in_registers && !vn.reg_compute_at_var.empty() && targets.size() == 1) {
                Func reg_w = wrap.in(targets[0]);
                attach_compute_at(reg_w, targets[0], vn.reg_compute_at_var);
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
                } else if (!rw_args.empty()) {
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
                    if (rvec >= 2) {
                        Var rxo("pg_vgr_xo"), rxi("pg_vgr_xi");
                        reg_w.split(rw_args[0], rxo, rxi, rvec, TailStrategy::RoundUp)
                            .vectorize(rxi)
                            .unroll(rxo);
                    } else if (reg_bound_for_dim(0) >= 2) {
                        reg_w.unroll(rw_args[0]);
                    }
                    for (size_t d = 1; d < rw_args.size(); ++d) {
                        if (reg_bound_for_dim(d) >= 2) {
                            reg_w.unroll(rw_args[d]);
                        }
                    }
                }
            }
            break;
        }

        case VirtualNodeKind::SplitCone: {
            const std::string eff_anchor = vn.effective_anchor_func();
            if (vi >= virtual_clone_handles.size() || !virtual_clone_handles[vi].defined() ||
                eff_anchor.empty() || vn.compute_at_var.empty()) {
                break;
            }
            auto anc_it = name_to_func.find(eff_anchor);
            if (anc_it == name_to_func.end() || anc_it->second.is_extern()) {
                break;
            }
            Func &cl = virtual_clone_handles[vi];
            if (vn.memory_type != MemoryType::Auto) {
                cl.store_in(vn.memory_type);
            }
            if (!vn.store_at_var.empty()) {
                attach_store_at(cl, anc_it->second, vn.store_at_var);
            }
            attach_compute_at(cl, anc_it->second, vn.compute_at_var);
            if (vn.hoist_storage && vn.memory_type != MemoryType::Stack &&
                vn.memory_type != MemoryType::Register) {
                const std::string &hoist_base = vn.store_at_var.empty() ? vn.compute_at_var : vn.store_at_var;
                const std::string hoist_v = resolve_legal_hoist_var_on_func(anc_it->second, hoist_base);
                if (!hoist_v.empty() && hoist_v != vn.compute_at_var) {
                    attach_hoist_storage(cl, anc_it->second, hoist_v);
                }
            }
            schedule_wrapper_tiling(cl, vn, target);
            break;
        }

        case VirtualNodeKind::FactorReduction: {
            auto rf_it = rfactor_handles.find(vn.stage_index);
            if (rf_it == rfactor_handles.end() || !rf_it->second.defined()) {
                break;
            }
            Func &intm = rf_it->second;
            if (vn.memory_type != MemoryType::Auto) {
                intm.store_in(vn.memory_type);
            }
            if (!vn.anchor_func.empty() && !vn.compute_at_var.empty()) {
                auto anc_it = name_to_func.find(vn.anchor_func);
                if (anc_it != name_to_func.end() && !anc_it->second.is_extern()) {
                    if (!vn.store_at_var.empty()) {
                        attach_store_at(intm, anc_it->second, vn.store_at_var);
                    }
                    attach_compute_at(intm, anc_it->second, vn.compute_at_var);
                }
            }
            if (!intm.args().empty() && vn.align_modulus > 0) {
                intm.align_storage(intm.args()[0], vn.align_modulus);
            }
            break;
        }
        }
    }
}

std::vector<std::string> emit_virtual_clone_decls_cpp(
    const FuncScheduleSpec &spec,
    const std::string &fc,
    bool is_extern,
    const std::map<std::string, size_t> &name_to_pos,
    const std::vector<std::string> &func_cnames,
    std::set<std::string> &used_identifiers,
    std::ostringstream &body_out) {
    std::vector<std::string> cnames(spec.virtual_nodes.size());
    if (is_extern || fc.empty()) {
        return cnames;
    }
    for (size_t i = 0; i < spec.virtual_nodes.size(); ++i) {
        const VirtualStageSpec &vn = spec.virtual_nodes[i];
        if (vn.kind != VirtualNodeKind::SplitCone || vn.compute_at_var.empty()) {
            continue;
        }
        std::vector<std::string> target_cnames;
        for (const std::string &cn : vn.consumer_funcs) {
            if (cn == spec.func_name) {
                continue;
            }
            auto it = name_to_pos.find(cn);
            if (it != name_to_pos.end() && !func_cnames[it->second].empty()) {
                target_cnames.push_back(func_cnames[it->second]);
            }
        }
        if (target_cnames.empty()) {
            continue;
        }
        const std::string cl_c = sanitize_ident(fc + "_vclone", "pg_vcl", used_identifiers);
        if (target_cnames.size() == 1) {
            body_out << "Func " << cl_c << " = " << fc << ".clone_in(" << target_cnames[0] << ");\n";
        } else {
            body_out << "Func " << cl_c << " = " << fc << ".clone_in({";
            for (size_t k = 0; k < target_cnames.size(); ++k) {
                if (k > 0) body_out << ", ";
                body_out << target_cnames[k];
            }
            body_out << "});\n";
        }
        cnames[i] = cl_c;
    }
    return cnames;
}

void emit_virtual_stage_nodes_cpp(
    const FuncScheduleSpec &spec,
    const std::string &fc,
    bool is_extern,
    const std::vector<std::string> &virtual_clone_cnames,
    const std::map<std::string, size_t> &name_to_pos,
    const std::vector<std::string> &func_cnames,
    const Target &target,
    std::set<std::string> &used_identifiers,
    std::ostringstream &body_out,
    const std::function<std::string(const std::string &, const std::string &)> &resolve_hoist_var) {
    (void)used_identifiers;
    if (spec.virtual_nodes.empty() || is_extern || fc.empty()) {
        return;
    }

    auto emit_tiling_block = [&](const std::string &wname, const VirtualStageSpec &vn) {
        body_out << "    const auto pg_va = " << wname << ".args();\n";
        if (vn.align_modulus > 0) {
            body_out << "    if (!pg_va.empty()) { " << wname << ".align_storage(pg_va[0], "
                     << vn.align_modulus << "); }\n";
        }
        const int vec_w = (std::max)(1, vn.vec_lanes);
        if (!target.has_gpu_feature()) {
            if (vec_w >= 2) {
                body_out << "    if (!pg_va.empty()) {\n"
                         << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xi(\"pg_vg_xi\");\n"
                         << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xi, " << vec_w
                         << ", TailStrategy::GuardWithIf).vectorize(pg_vg_xi);\n"
                         << "    }\n";
            }
            return;
        }
        const int bx = (std::max)(2, vn.bx);
        const int by = (std::max)(1, vn.by);
        if (vec_w >= 2) {
            body_out << "    if (pg_va.size() == 1) {\n"
                     << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xvec(\"pg_vg_xvec\"), pg_vg_xi(\"pg_vg_xi\"), pg_vg_xv(\"pg_vg_xv\");\n"
                     << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xvec, " << (bx * vec_w)
                     << ", TailStrategy::GuardWithIf).split(pg_vg_xvec, pg_vg_xi, pg_vg_xv, " << vec_w
                     << ", TailStrategy::GuardWithIf).reorder(pg_vg_xv, pg_vg_xo, pg_vg_xi).vectorize(pg_vg_xv).gpu_threads(pg_vg_xi);\n";
            if (vn.unroll_outer >= 2) {
                body_out << "        " << wname << ".unroll(pg_vg_xo, " << vn.unroll_outer << ", TailStrategy::GuardWithIf);\n";
            }
            body_out << "    } else if (pg_va.size() >= 2) {\n"
                     << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xvec(\"pg_vg_xvec\"), pg_vg_xi(\"pg_vg_xi\"), pg_vg_xv(\"pg_vg_xv\");\n"
                     << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xvec, " << (bx * vec_w)
                     << ", TailStrategy::GuardWithIf).split(pg_vg_xvec, pg_vg_xi, pg_vg_xv, " << vec_w
                     << ", TailStrategy::GuardWithIf);\n";
            if (by >= 2) {
                body_out << "        Var pg_vg_yo(\"pg_vg_yo\"), pg_vg_yi(\"pg_vg_yi\");\n"
                         << "        " << wname << ".split(pg_va[1], pg_vg_yo, pg_vg_yi, " << by
                         << ", TailStrategy::GuardWithIf);\n";
            }
            body_out << "        std::vector<VarOrRVar> pg_vo = {pg_vg_xv};\n"
                     << "        for (size_t pg_d = 2; pg_d < pg_va.size(); ++pg_d) { pg_vo.emplace_back(pg_va[pg_d]); }\n"
                     << "        pg_vo.emplace_back(pg_vg_xo);\n";
            if (by >= 2) {
                body_out << "        pg_vo.emplace_back(pg_vg_yo);\n"
                         << "        pg_vo.emplace_back(pg_vg_xi); pg_vo.emplace_back(pg_vg_yi);\n"
                         << "        " << wname << ".reorder(pg_vo).vectorize(pg_vg_xv).gpu_threads(pg_vg_xi).gpu_threads(pg_vg_yi);\n";
            } else {
                body_out << "        pg_vo.emplace_back(pg_vg_xi); pg_vo.emplace_back(pg_va[1]);\n"
                         << "        " << wname << ".reorder(pg_vo).vectorize(pg_vg_xv).gpu_threads(pg_vg_xi).gpu_threads(pg_va[1]);\n";
            }
            body_out << "    }\n";
        } else {
            body_out << "    if (pg_va.size() == 1) {\n"
                     << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xi(\"pg_vg_xi\");\n"
                     << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xi, " << bx
                     << ", TailStrategy::GuardWithIf).reorder(pg_vg_xo, pg_vg_xi).gpu_threads(pg_vg_xi);\n"
                     << "    } else if (pg_va.size() >= 2) {\n"
                     << "        Var pg_vg_xo(\"pg_vg_xo\"), pg_vg_xi(\"pg_vg_xi\");\n"
                     << "        " << wname << ".split(pg_va[0], pg_vg_xo, pg_vg_xi, " << bx
                     << ", TailStrategy::GuardWithIf);\n";
            if (by >= 2) {
                body_out << "        Var pg_vg_yo(\"pg_vg_yo\"), pg_vg_yi(\"pg_vg_yi\");\n"
                         << "        " << wname << ".split(pg_va[1], pg_vg_yo, pg_vg_yi, " << by
                         << ", TailStrategy::GuardWithIf);\n";
            }
            body_out << "        std::vector<VarOrRVar> pg_vo;\n"
                     << "        for (size_t pg_d = 2; pg_d < pg_va.size(); ++pg_d) { pg_vo.emplace_back(pg_va[pg_d]); }\n"
                     << "        pg_vo.emplace_back(pg_vg_xo);\n";
            if (by >= 2) {
                body_out << "        pg_vo.emplace_back(pg_vg_yo);\n"
                         << "        pg_vo.emplace_back(pg_vg_xi); pg_vo.emplace_back(pg_vg_yi);\n"
                         << "        " << wname << ".reorder(pg_vo).gpu_threads(pg_vg_xi).gpu_threads(pg_vg_yi);\n";
            } else {
                body_out << "        pg_vo.emplace_back(pg_vg_xi); pg_vo.emplace_back(pg_va[1]);\n"
                         << "        " << wname << ".reorder(pg_vo).gpu_threads(pg_vg_xi).gpu_threads(pg_va[1]);\n";
            }
            body_out << "    }\n";
        }
    };

    for (size_t vi = 0; vi < spec.virtual_nodes.size(); ++vi) {
        const VirtualStageSpec &vn = spec.virtual_nodes[vi];
        const bool is_gpu_mem = (vn.memory_type == MemoryType::GPUShared ||
                                 vn.memory_type == MemoryType::GPUSharedAsync);
        if ((is_gpu_mem && !target.has_gpu_feature()) ||
            (vn.memory_type == MemoryType::Stack && target.has_gpu_feature())) {
            continue;
        }

        if (vn.kind == VirtualNodeKind::SelfWrapRoot) {
            const int vec_w = (std::max)(1, vn.vec_lanes);
            std::vector<std::string> sw_targets;
            for (const std::string &cn : vn.consumer_funcs) {
                if (cn == spec.func_name) continue;
                auto cit = name_to_pos.find(cn);
                if (cit != name_to_pos.end() && !func_cnames[cit->second].empty()) {
                    sw_targets.push_back(func_cnames[cit->second]);
                }
            }
            std::string in_call = ".in()";
            if (sw_targets.size() == 1) {
                in_call = ".in(" + sw_targets[0] + ")";
            } else if (sw_targets.size() > 1) {
                in_call = ".in({";
                for (size_t ti = 0; ti < sw_targets.size(); ++ti) {
                    if (ti > 0) in_call += ", ";
                    in_call += sw_targets[ti];
                }
                in_call += "})";
            }
            body_out << "{\n"
                     << "    Func pg_sw = " << fc << in_call << ";\n"
                     << "    pg_sw.compute_root();\n"
                     << "    const auto pg_swa = pg_sw.args();\n"
                     << "    if (!pg_swa.empty()) {\n";
            if (target.has_gpu_feature()) {
                if (vn.reg_unroll_x >= 2) {
                    const int x_tile = (std::max)(1, vn.reg_unroll_y);
                    const int s_dim = vn.reg_unroll_x;
                    const int z_thr = (std::max)(8, vn.bx);
                    const char *mt = mem_type_to_cpp(
                        vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::GPUShared);
                    body_out << "        if (pg_swa.size() >= 3 && " << s_dim << " < static_cast<int>(pg_swa.size())) {\n"
                             << "            Var pg_sw_xo(\"pg_sw_xo\"), pg_sw_xi(\"pg_sw_xi\"), pg_sw_zo(\"pg_sw_zo\"), pg_sw_zi(\"pg_sw_zi\");\n"
                             << "            pg_sw.split(pg_swa[0], pg_sw_xo, pg_sw_xi, " << x_tile << ", TailStrategy::GuardWithIf)\n"
                             << "                 .split(pg_swa[" << s_dim << "], pg_sw_zo, pg_sw_zi, " << z_thr << ", TailStrategy::GuardWithIf);\n"
                             << "            Var pg_cur = pg_sw_xo;\n"
                             << "            for (size_t pg_d = 1; pg_d < pg_swa.size(); ++pg_d) {\n"
                             << "                if (static_cast<int>(pg_d) == " << s_dim << " || (pg_d + 1 == pg_swa.size() && pg_swa.size() >= 4)) { continue; }\n"
                             << "                Var pg_nxt(\"pg_sw_bz_\" + std::to_string(pg_d));\n"
                             << "                pg_sw.fuse(pg_cur, pg_swa[pg_d], pg_nxt);\n"
                             << "                pg_cur = pg_nxt;\n"
                             << "            }\n"
                             << "            std::vector<VarOrRVar> pg_swo = {pg_sw_xi, pg_sw_zi, pg_sw_zo};\n"
                             << "            if (pg_swa.size() >= 4 && " << s_dim << " != static_cast<int>(pg_swa.size()) - 1) { pg_swo.emplace_back(pg_swa.back()); }\n"
                             << "            pg_swo.push_back(pg_cur);\n"
                             << "            pg_sw.reorder(pg_swo).gpu_threads(pg_sw_xi).gpu_threads(pg_sw_zi).gpu_blocks(pg_cur);\n"
                             << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_cur);\n"
                             << "        }\n";
                    body_out << "    }\n}\n";
                    continue;
                }
                const int threads = (std::max)(16, vn.bx);
                const char *mt = mem_type_to_cpp(
                    vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::GPUShared);
                if (vec_w >= 2) {
                    body_out << "        Var pg_sw_xo(\"pg_sw_xo\"), pg_sw_xvec(\"pg_sw_xvec\"), pg_sw_xi(\"pg_sw_xi\"), pg_sw_xv(\"pg_sw_xv\");\n"
                             << "        pg_sw.split(pg_swa[0], pg_sw_xo, pg_sw_xvec, " << (threads * vec_w)
                             << ", TailStrategy::GuardWithIf).split(pg_sw_xvec, pg_sw_xi, pg_sw_xv, " << vec_w
                             << ", TailStrategy::GuardWithIf);\n"
                             << "        std::vector<VarOrRVar> pg_swo = {pg_sw_xv, pg_sw_xo, pg_sw_xi};\n"
                             << "        for (size_t pg_d = 1; pg_d < pg_swa.size(); ++pg_d) { pg_swo.emplace_back(pg_swa[pg_d]); }\n"
                             << "        pg_sw.reorder(pg_swo).vectorize(pg_sw_xv).gpu_threads(pg_sw_xi);\n";
                } else {
                    body_out << "        Var pg_sw_xo(\"pg_sw_xo\"), pg_sw_xi(\"pg_sw_xi\");\n"
                             << "        pg_sw.split(pg_swa[0], pg_sw_xo, pg_sw_xi, " << threads
                             << ", TailStrategy::GuardWithIf);\n"
                             << "        std::vector<VarOrRVar> pg_swo = {pg_sw_xo, pg_sw_xi};\n"
                             << "        for (size_t pg_d = 1; pg_d < pg_swa.size(); ++pg_d) { pg_swo.emplace_back(pg_swa[pg_d]); }\n"
                             << "        pg_sw.reorder(pg_swo).gpu_threads(pg_sw_xi);\n";
                }
                body_out << "        if (pg_swa.size() == 1) {\n"
                         << "            pg_sw.gpu_blocks(pg_sw_xo);\n"
                         << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_sw_xo);\n"
                         << "        } else if (pg_swa.size() == 2) {\n"
                         << "            pg_sw.gpu_blocks(pg_swa[1]);\n"
                         << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_swa[1]);\n"
                         << "        } else {\n"
                         << "            Var pg_cur = pg_swa[1];\n"
                         << "            for (size_t pg_d = 2; pg_d < pg_swa.size(); ++pg_d) {\n"
                         << "                Var pg_nxt(\"pg_sw_bz_\" + std::to_string(pg_d));\n"
                         << "                pg_sw.fuse(pg_cur, pg_swa[pg_d], pg_nxt);\n"
                         << "                pg_cur = pg_nxt;\n"
                         << "            }\n"
                         << "            pg_sw.gpu_blocks(pg_cur);\n"
                         << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_cur);\n"
                         << "        }\n";
            } else {
                const char *mt = mem_type_to_cpp(
                    vn.memory_type != MemoryType::Auto ? vn.memory_type : MemoryType::Stack);
                body_out << "        Var pg_sw_xo(\"pg_sw_xo\"), pg_sw_xi(\"pg_sw_xi\");\n";
                if (vec_w >= 2) {
                    body_out << "        pg_sw.split(pg_swa[0], pg_sw_xo, pg_sw_xi, " << vec_w
                             << ", TailStrategy::GuardWithIf).vectorize(pg_sw_xi);\n";
                }
                body_out << "        if (pg_swa.size() >= 2) {\n";
                if (vn.by >= 2) {
                    body_out << "            Var pg_sw_yo(\"pg_sw_yo\"), pg_sw_yi(\"pg_sw_yi\");\n"
                             << "            pg_sw.split(pg_swa.back(), pg_sw_yo, pg_sw_yi, " << vn.by
                             << ", TailStrategy::GuardWithIf).parallel(pg_sw_yo);\n"
                             << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_sw_yi);\n";
                } else {
                    body_out << "            pg_sw.parallel(pg_swa.back());\n"
                             << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_swa.back());\n";
                }
                body_out << "        } else {\n"
                         << "            Var pg_pv = " << (vec_w >= 2 ? "pg_sw_xo" : "pg_swa[0]") << ";\n"
                         << "            pg_sw.parallel(pg_pv);\n"
                         << "            " << fc << ".store_in(" << mt << ").compute_at(pg_sw, pg_pv);\n"
                         << "        }\n";
            }
            body_out << "    }\n}\n";
            continue;
        }

        if (vn.kind == VirtualNodeKind::WrapEdge) {
            const std::string eff_anchor = vn.effective_anchor_func();
            auto anc_it = name_to_pos.find(eff_anchor);
            if (anc_it == name_to_pos.end() || func_cnames[anc_it->second].empty() ||
                vn.compute_at_var.empty()) {
                continue;
            }
            std::vector<std::string> target_cnames;
            for (const std::string &cn : vn.consumer_funcs) {
                if (cn == spec.func_name) continue;
                auto cit = name_to_pos.find(cn);
                if (cit != name_to_pos.end() && !func_cnames[cit->second].empty()) {
                    target_cnames.push_back(func_cnames[cit->second]);
                }
            }
            if (!vn.consumer_funcs.empty() && target_cnames.empty()) {
                continue;
            }
            const std::string &anc_c = func_cnames[anc_it->second];
            if (vn.memory_type == MemoryType::Register && vn.stage_loads_in_registers &&
                (target_cnames.size() == 1 || vn.consumer_funcs.empty())) {
                const std::string &reg_var =
                    vn.reg_compute_at_var.empty() ? vn.compute_at_var : vn.reg_compute_at_var;
                const int rvec = (std::max)(1, vn.reg_vec_lanes);
                body_out << "{\n"
                         << "    Func pg_vgr = " << fc << ".in("
                         << (target_cnames.size() == 1 ? target_cnames[0] : "") << ");\n"
                         << "    {\n"
                         << "        bool pg_is_rv = false;\n"
                         << "        for (int pg_u = 0; pg_u < " << anc_c << ".num_update_definitions(); ++pg_u) {\n"
                         << "            for (const auto &pg_d : " << anc_c << ".update(pg_u).get_schedule().dims()) {\n"
                         << "                if (pg_d.var == \"" << reg_var << "\" || "
                         << "(pg_d.var.size() > " << (reg_var.size() + 1)
                         << " && pg_d.var.substr(pg_d.var.size() - " << (reg_var.size() + 1)
                         << ") == \"." << reg_var << "\")) { pg_is_rv = pg_d.is_rvar(); }\n"
                         << "            }\n"
                         << "        }\n"
                         << "        if (pg_is_rv) { pg_vgr.compute_at(" << anc_c << ", RVar(\"" << reg_var << "\")); }\n"
                         << "        else { pg_vgr.compute_at(" << anc_c << ", Var(\"" << reg_var << "\")); }\n"
                         << "    }\n"
                         << "    const auto pg_rva = pg_vgr.args();\n";
                if (target.has_gpu_feature()) {
                    body_out << "    pg_vgr.store_in(MemoryType::Register);\n";
                    for (size_t d = 0; d < vn.bound_extents.size(); ++d) {
                        if (vn.bound_extents[d].extent >= 1) {
                            body_out << "    if (pg_rva.size() > " << d << ") { pg_vgr.bound_extent(pg_rva[" << d << "], "
                                     << vn.bound_extents[d].extent << "); }\n";
                        }
                    }
                    if (rvec >= 2) {
                        body_out << "    if (!pg_rva.empty()) {\n"
                                 << "        Var pg_vgr_xo(\"pg_vgr_xo\"), pg_vgr_xi(\"pg_vgr_xi\");\n"
                                 << "        pg_vgr.split(pg_rva[0], pg_vgr_xo, pg_vgr_xi, " << rvec
                                 << ", TailStrategy::RoundUp).vectorize(pg_vgr_xi).unroll(pg_vgr_xo);\n"
                                 << "    }\n";
                    } else if (!vn.bound_extents.empty() && vn.bound_extents[0].extent >= 2) {
                        body_out << "    if (!pg_rva.empty()) { pg_vgr.unroll(pg_rva[0]); }\n";
                    }
                    for (size_t d = 1; d < vn.bound_extents.size() || (d == 1 && vn.reg_unroll_y >= 2); ++d) {
                        const bool has_be_unroll =
                            (d < vn.bound_extents.size() && vn.bound_extents[d].extent >= 2);
                        const bool has_y_unroll = (d == 1 && vn.reg_unroll_y >= 2);
                        if (has_be_unroll || has_y_unroll) {
                            body_out << "    if (pg_rva.size() > " << d << ") { pg_vgr.unroll(pg_rva[" << d << "]); }\n";
                        }
                    }
                }
                body_out << "}\n";
                continue;
            }
            body_out << "{\n    Func pg_vw = " << fc << ".in(";
            if (target_cnames.size() == 1) {
                body_out << target_cnames[0];
            } else if (target_cnames.size() >= 2) {
                body_out << "{";
                for (size_t k = 0; k < target_cnames.size(); ++k) {
                    if (k > 0) body_out << ", ";
                    body_out << target_cnames[k];
                }
                body_out << "}";
            }
            body_out << ");\n";
            if (vn.memory_type != MemoryType::Auto) {
                body_out << "    pg_vw.store_in(" << mem_type_to_cpp(vn.memory_type) << ");\n";
            }
            if (!vn.store_at_var.empty()) {
                if (vn.store_at_var == "__root") {
                    body_out << "    pg_vw.store_root();\n";
                } else {
                    body_out << "    pg_vw.store_at(" << anc_c << ", Var(\"" << vn.store_at_var << "\"));\n";
                }
            }
            body_out << "    {\n"
                     << "        bool pg_is_rv = false;\n"
                     << "        for (int pg_u = 0; pg_u < " << anc_c << ".num_update_definitions(); ++pg_u) {\n"
                     << "            for (const auto &pg_d : " << anc_c << ".update(pg_u).get_schedule().dims()) {\n"
                     << "                if (pg_d.var == \"" << vn.compute_at_var << "\" || "
                     << "(pg_d.var.size() > " << (vn.compute_at_var.size() + 1)
                     << " && pg_d.var.substr(pg_d.var.size() - " << (vn.compute_at_var.size() + 1)
                     << ") == \"." << vn.compute_at_var << "\")) { pg_is_rv = pg_d.is_rvar(); }\n"
                     << "            }\n"
                     << "        }\n"
                     << "        if (pg_is_rv) { pg_vw.compute_at(" << anc_c << ", RVar(\"" << vn.compute_at_var << "\")); }\n"
                     << "        else { pg_vw.compute_at(" << anc_c << ", Var(\"" << vn.compute_at_var << "\")); }\n"
                     << "    }\n";
            if (!target.has_gpu_feature() && vn.hoist_storage &&
                vn.memory_type != MemoryType::Stack && vn.memory_type != MemoryType::Register &&
                resolve_hoist_var) {
                const std::string &hoist_base = vn.store_at_var.empty() ? vn.compute_at_var : vn.store_at_var;
                const std::string hoist_v = resolve_hoist_var(eff_anchor, hoist_base);
                if (!hoist_v.empty() && hoist_v != vn.compute_at_var) {
                    body_out << "    pg_vw.hoist_storage(" << anc_c << ", Var(\"" << hoist_v << "\"));\n";
                }
            }
            emit_tiling_block("pg_vw", vn);
            if (!vn.compute_with_peer_func.empty() && vn.compute_with_peer_func != spec.func_name &&
                target_cnames.size() == 1) {
                auto peer_it = name_to_pos.find(vn.compute_with_peer_func);
                if (peer_it != name_to_pos.end() && !func_cnames[peer_it->second].empty()) {
                    body_out << "    {\n"
                             << "        Func pg_peer_vw = " << func_cnames[peer_it->second] << ".in(" << target_cnames[0] << ");\n"
                             << "        pg_vw.compute_with(pg_peer_vw, Var(\"pg_vg_xi\"));\n"
                             << "    }\n";
                }
            }
            if (vn.stage_loads_in_registers && !vn.reg_compute_at_var.empty() && target_cnames.size() == 1) {
                const int rvec = (std::max)(1, vn.reg_vec_lanes);
                body_out << "    {\n"
                         << "        Func pg_vgr = pg_vw.in(" << target_cnames[0] << ");\n"
                         << "        pg_vgr.compute_at(" << target_cnames[0] << ", Var(\"" << vn.reg_compute_at_var << "\"));\n"
                         << "        const auto pg_rva = pg_vgr.args();\n";
                if (!target.has_gpu_feature()) {
                    body_out << "        pg_vgr.store_in(MemoryType::Stack);\n";
                    if (rvec >= 2) {
                        body_out << "        if (!pg_rva.empty()) { Var pg_vgr_xo(\"pg_vgr_xo\"), pg_vgr_xi(\"pg_vgr_xi\"); pg_vgr.split(pg_rva[0], pg_vgr_xo, pg_vgr_xi, "
                                 << rvec << ", TailStrategy::RoundUp).vectorize(pg_vgr_xi); }\n";
                    }
                    if (vn.reg_unroll_y >= 2) {
                        body_out << "        if (pg_rva.size() >= 2) { pg_vgr.unroll(pg_rva[1], " << vn.reg_unroll_y << ", TailStrategy::GuardWithIf); }\n";
                    }
                } else if (rvec >= 2 || !vn.bound_extents.empty()) {
                    body_out << "        pg_vgr.store_in(MemoryType::Register);\n";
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
                    for (size_t d = 0; d < vn.bound_extents.size() || d < 2; ++d) {
                        const int ext = reg_bound_for_dim(d);
                        if (!vn.bound_extents.empty() || d == 0 || (d == 1 && ext >= 2)) {
                            body_out << "        if (pg_rva.size() > " << d << ") { pg_vgr.bound_extent(pg_rva[" << d << "], " << ext << "); }\n";
                        }
                    }
                    if (rvec >= 2) {
                        body_out << "        if (!pg_rva.empty()) {\n"
                                 << "            Var pg_vgr_xo(\"pg_vgr_xo\"), pg_vgr_xi(\"pg_vgr_xi\");\n"
                                 << "            pg_vgr.split(pg_rva[0], pg_vgr_xo, pg_vgr_xi, " << rvec
                                 << ", TailStrategy::RoundUp).vectorize(pg_vgr_xi).unroll(pg_vgr_xo);\n"
                                 << "        }\n";
                    } else if (reg_bound_for_dim(0) >= 2) {
                        body_out << "        if (!pg_rva.empty()) { pg_vgr.unroll(pg_rva[0]); }\n";
                    }
                    const size_t max_d = (std::max)(size_t{2}, vn.bound_extents.size());
                    for (size_t d = 1; d < max_d; ++d) {
                        if (reg_bound_for_dim(d) >= 2) {
                            body_out << "        if (pg_rva.size() > " << d << ") { pg_vgr.unroll(pg_rva[" << d << "]); }\n";
                        }
                    }
                }
                body_out << "    }\n";
            }
            body_out << "}\n";
            continue;
        }

        if (vn.kind == VirtualNodeKind::SplitCone &&
            vi < virtual_clone_cnames.size() && !virtual_clone_cnames[vi].empty()) {
            const std::string eff_anchor = vn.effective_anchor_func();
            auto anc_it = name_to_pos.find(eff_anchor);
            if (anc_it == name_to_pos.end() || func_cnames[anc_it->second].empty() ||
                vn.compute_at_var.empty()) {
                continue;
            }
            const std::string &cl_c = virtual_clone_cnames[vi];
            const std::string &anc_c = func_cnames[anc_it->second];
            body_out << "{\n";
            if (vn.memory_type != MemoryType::Auto) {
                body_out << "    " << cl_c << ".store_in(" << mem_type_to_cpp(vn.memory_type) << ");\n";
            }
            if (!vn.store_at_var.empty()) {
                if (vn.store_at_var == "__root") {
                    body_out << "    " << cl_c << ".store_root();\n";
                } else {
                    body_out << "    " << cl_c << ".store_at(" << anc_c << ", Var(\"" << vn.store_at_var << "\"));\n";
                }
            }
            body_out << "    " << cl_c << ".compute_at(" << anc_c << ", Var(\"" << vn.compute_at_var << "\"));\n";
            if (vn.hoist_storage && vn.memory_type != MemoryType::Stack &&
                vn.memory_type != MemoryType::Register && resolve_hoist_var) {
                const std::string &hoist_base = vn.store_at_var.empty() ? vn.compute_at_var : vn.store_at_var;
                const std::string hoist_v = resolve_hoist_var(eff_anchor, hoist_base);
                if (!hoist_v.empty() && hoist_v != vn.compute_at_var) {
                    body_out << "    " << cl_c << ".hoist_storage(" << anc_c << ", Var(\"" << hoist_v << "\"));\n";
                }
            }
            emit_tiling_block(cl_c, vn);
            body_out << "}\n";
        }
    }
}

void write_virtual_nodes_json(std::ostream &oss, const std::vector<VirtualStageSpec> &nodes) {
    oss << "      \"virtual_nodes\": [";
    for (size_t i = 0; i < nodes.size(); ++i) {
        const VirtualStageSpec &vn = nodes[i];
        if (i > 0) oss << ", ";
        oss << "{ \"kind\": \"" << virtual_kind_to_str(vn.kind) << "\", \"consumer_funcs\": [";
        for (size_t c = 0; c < vn.consumer_funcs.size(); ++c) {
            if (c > 0) oss << ", ";
            oss << "\"" << json_escape(vn.consumer_funcs[c]) << "\"";
        }
        oss << "], \"anchor_func\": \"" << json_escape(vn.anchor_func)
            << "\", \"compute_at_var\": \"" << json_escape(vn.compute_at_var)
            << "\", \"store_at_var\": \"" << json_escape(vn.store_at_var)
            << "\", \"compute_with_peer_func\": \"" << json_escape(vn.compute_with_peer_func)
            << "\", \"memory_type\": \"" << mem_type_to_str(vn.memory_type)
            << "\", \"hoist_storage\": " << (vn.hoist_storage ? "true" : "false")
            << ", \"stage_index\": " << vn.stage_index
            << ", \"bx\": " << vn.bx
            << ", \"by\": " << vn.by
            << ", \"vec_lanes\": " << vn.vec_lanes
            << ", \"unroll_outer\": " << vn.unroll_outer
            << ", \"align_modulus\": " << vn.align_modulus
            << ", \"est_bytes\": " << vn.est_bytes
            << ", \"stage_loads_in_registers\": " << (vn.stage_loads_in_registers ? "true" : "false")
            << ", \"reg_compute_at_var\": \"" << json_escape(vn.reg_compute_at_var)
            << "\", \"reg_vec_lanes\": " << vn.reg_vec_lanes
            << ", \"reg_unroll_x\": " << vn.reg_unroll_x
            << ", \"reg_unroll_y\": " << vn.reg_unroll_y
            << ", \"bound_extents\": [";
        for (size_t b = 0; b < vn.bound_extents.size(); ++b) {
            if (b > 0) oss << ", ";
            oss << "{ \"dim_var\": \"" << json_escape(vn.bound_extents[b].dim_var)
                << "\", \"extent\": " << vn.bound_extents[b].extent << " }";
        }
        oss << "] }";
    }
    oss << "],\n";
}

std::vector<VirtualStageSpec> parse_virtual_nodes_json(const std::vector<JsonValue> &arr) {
    std::vector<VirtualStageSpec> out;
    out.reserve(arr.size());
    for (const JsonValue &v : arr) {
        if (v.type != JsonType::Object) {
            continue;
        }
        VirtualStageSpec vn;
        const auto &o = v.object_val;
        if (auto it = o.find("kind"); it != o.end() && it->second.type == JsonType::String) {
            vn.kind = virtual_kind_from_str(it->second.str_val);
        }
        if (auto it = o.find("consumer_funcs"); it != o.end() && it->second.type == JsonType::Array) {
            for (const JsonValue &cv : it->second.array_val) {
                if (cv.type == JsonType::String && !cv.str_val.empty()) {
                    vn.consumer_funcs.push_back(cv.str_val);
                }
            }
        }
        if (auto it = o.find("anchor_func"); it != o.end() && it->second.type == JsonType::String) {
            vn.anchor_func = it->second.str_val;
        }
        if (auto it = o.find("compute_at_var"); it != o.end() && it->second.type == JsonType::String) {
            vn.compute_at_var = it->second.str_val;
        }
        if (auto it = o.find("store_at_var"); it != o.end() && it->second.type == JsonType::String) {
            vn.store_at_var = it->second.str_val;
        }
        if (auto it = o.find("compute_with_peer_func"); it != o.end() && it->second.type == JsonType::String) {
            vn.compute_with_peer_func = it->second.str_val;
        }
        if (auto it = o.find("memory_type"); it != o.end() && it->second.type == JsonType::String) {
            vn.memory_type = mem_type_from_str(it->second.str_val);
        }
        json_read_bool(o, "virtual_node", "hoist_storage", &vn.hoist_storage, kVirtJsonLabel);
        json_read_int(o, "virtual_node", "stage_index", 0, &vn.stage_index, kVirtJsonLabel);
        json_read_int(o, "virtual_node", "bx", 1, &vn.bx, kVirtJsonLabel);
        json_read_int(o, "virtual_node", "by", 1, &vn.by, kVirtJsonLabel);
        json_read_int(o, "virtual_node", "vec_lanes", 1, &vn.vec_lanes, kVirtJsonLabel);
        json_read_int(o, "virtual_node", "unroll_outer", 1, &vn.unroll_outer, kVirtJsonLabel);
        json_read_int(o, "virtual_node", "align_modulus", 0, &vn.align_modulus, kVirtJsonLabel);
        json_read_uint64(o, "virtual_node", "est_bytes", 0, &vn.est_bytes, kVirtJsonLabel);
        json_read_bool(o, "virtual_node", "stage_loads_in_registers", &vn.stage_loads_in_registers, kVirtJsonLabel);
        if (auto it = o.find("reg_compute_at_var"); it != o.end() && it->second.type == JsonType::String) {
            vn.reg_compute_at_var = it->second.str_val;
        }
        json_read_int(o, "virtual_node", "reg_vec_lanes", 1, &vn.reg_vec_lanes, kVirtJsonLabel);
        json_read_int(o, "virtual_node", "reg_unroll_x", 1, &vn.reg_unroll_x, kVirtJsonLabel);
        json_read_int(o, "virtual_node", "reg_unroll_y", 1, &vn.reg_unroll_y, kVirtJsonLabel);
        if (auto it = o.find("bound_extents"); it != o.end() && it->second.type == JsonType::Array) {
            for (const JsonValue &bev : it->second.array_val) {
                if (bev.type != JsonType::Object) continue;
                BoundExtentSpec be;
                if (auto dv = bev.object_val.find("dim_var");
                    dv != bev.object_val.end() && dv->second.type == JsonType::String) {
                    be.dim_var = dv->second.str_val;
                }
                json_read_int(bev.object_val, "virtual_node.bound_extent", "extent", 0, &be.extent, kVirtJsonLabel);
                if (!be.dim_var.empty() && be.extent > 0) {
                    vn.bound_extents.push_back(std::move(be));
                }
            }
        }
        out.push_back(std::move(vn));
    }
    return out;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
