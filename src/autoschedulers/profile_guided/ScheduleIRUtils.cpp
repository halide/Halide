#include "ScheduleIRUtils.h"

#include <algorithm>
#include <utility>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

std::string short_dim_name(const std::string &qualified_dim) {
    size_t dot = qualified_dim.rfind('.');
    if (dot == std::string::npos) {
        return qualified_dim;
    }
    return qualified_dim.substr(dot + 1);
}

bool dim_name_matches(const std::string &dim_var, const std::string &name) {
    if (dim_var == name) {
        return true;
    }
    return dim_var.size() > name.size() &&
           dim_var[dim_var.size() - name.size() - 1] == '.' &&
           dim_var.compare(dim_var.size() - name.size(), name.size(), name) == 0;
}

const Dim *find_dims_entry(const std::vector<Dim> &dims, const std::string &var_name) {
    for (const auto &d : dims) {
        if (dim_name_matches(d.var, var_name)) {
            return &d;
        }
    }
    return nullptr;
}

bool is_rvar_on_func(const Func &f, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost" || var_name == "__root") {
        return false;
    }
    if (!f.is_extern() && f.function().has_pure_definition()) {
        if (const Dim *d = find_dims_entry(f.function().definition().schedule().dims(), var_name)) {
            return d->is_rvar();
        }
    }
    for (const auto &upd : f.function().updates()) {
        if (const Dim *d = find_dims_entry(upd.schedule().dims(), var_name)) {
            return d->is_rvar();
        }
    }
    return false;
}

void compute_at_target(Func &f, const Func &anchor, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost") {
        f.compute_at(anchor, Var::outermost());
    } else if (is_rvar_on_func(anchor, var_name)) {
        f.compute_at(anchor, RVar(var_name));
    } else {
        f.compute_at(anchor, Var(var_name));
    }
}

void store_at_target(Func &f, const Func &anchor, const std::string &var_name) {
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

void hoist_storage_target(Func &f, const Func &anchor, const std::string &var_name) {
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

bool is_hoist_sentinel(const std::string &anchor_var) {
    return anchor_var.empty() || anchor_var == "__outermost" || anchor_var == "__root";
}

std::string select_legal_hoist_var(const std::vector<std::vector<std::string>> &chains,
                                   const std::string &anchor_var) {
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

std::string resolve_legal_hoist_var(const Func &anchor, const std::string &anchor_var) {
    if (is_hoist_sentinel(anchor_var)) {
        return anchor_var;
    }

    std::vector<std::vector<std::string>> chains;
    auto add_chain = [&](const std::vector<Dim> &dims) {
        for (size_t pos = 0; pos < dims.size(); ++pos) {
            if (!dim_name_matches(dims[pos].var, anchor_var)) {
                continue;
            }
            std::vector<std::string> chain;
            for (size_t p = pos; p < dims.size(); ++p) {
                chain.push_back(short_dim_name(dims[p].var));
                if (dims[p].is_parallel()) {
                    break;
                }
            }
            chains.push_back(std::move(chain));
            return;
        }
    };
    if (!anchor.is_extern() && anchor.function().has_pure_definition()) {
        add_chain(anchor.function().definition().schedule().dims());
    }
    for (const auto &upd : anchor.function().updates()) {
        add_chain(upd.schedule().dims());
    }
    return select_legal_hoist_var(chains, anchor_var);
}

TailStrategy sanitize_tail_strategy(TailStrategy tail, bool is_rvar, int stage_index) {
    if (is_rvar) {
        if (tail != TailStrategy::GuardWithIf && tail != TailStrategy::Auto) {
            return TailStrategy::GuardWithIf;
        }
        return tail;
    }
    if (stage_index >= 1 && tail == TailStrategy::ShiftInwards) {
        return TailStrategy::GuardWithIf;
    }
    return tail;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
