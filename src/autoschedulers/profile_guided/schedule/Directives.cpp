#include "schedule/Directives.h"

#include "analysis/Analyzer.h"

#include <algorithm>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

namespace {

bool func_has_storage_dim(const Func &f, const std::string &var_name) {
    const auto &sdims = f.function().schedule().storage_dims();
    for (const auto &sd : sdims) {
        if (dim_name_matches(sd.var, var_name)) {
            return true;
        }
    }
    return false;
}

const Dim *find_stage_dim_entry(const Stage &stage, const std::string &var_name) {
    return find_dims_entry(stage.get_schedule().dims(), var_name);
}

bool storage_args_contain(const std::vector<std::string> &storage_args, const std::string &var_name) {
    return std::any_of(storage_args.begin(), storage_args.end(),
                       [&](const std::string &a) { return dim_name_matches(a, var_name); });
}

bool sme_streaming_profiler_incompatible(const HardwareCapabilities &caps) {
    for (const ComputeUnitSpec &u : caps.compute_units) {
        if (u.kind == ComputeUnitKind::StreamingSIMD && !u.compatible_with_profiler) {
            return true;
        }
    }
    return !caps.is_gpu;
}

}  // namespace

TargetDirectiveRegistry::TargetDirectiveRegistry() {
    // 1. ARM SME2 `.sme_streaming(var)`
    handlers_.push_back(TargetDirectiveHandler{
        TargetDirectiveKind::SMEStreaming,
        "SMEStreaming",
        [](uint64_t mask) {
            return (mask & directive_bit(ScheduleDirective::SMEStreaming)) != 0;
        },
        [](const HardwareCapabilities &caps) {
            return sme_streaming_profiler_incompatible(caps);
        },
        [](const TargetDirective &, bool, const HardwareCapabilities &caps) {
            return !caps.is_gpu && caps.find_unit("arm_sme2_streaming") != nullptr;
        },
        /*apply_func=*/nullptr,
        [](Stage &stage, const TargetDirective &td, const Target &target) {
            if (td.var_name.empty() || target.has_gpu_feature() ||
                !target.has_feature(Target::SME2) || target.sme_streaming_vector_bits() <= 0) {
                return;
            }
            if (td.var_name == "__outermost") {
                stage.sme_streaming(Var::outermost());
            } else if (const Dim *sd = find_stage_dim_entry(stage, td.var_name)) {
                stage.sme_streaming(sd->is_rvar() ? VarOrRVar(RVar(td.var_name)) : VarOrRVar(Var(td.var_name)));
            }
        },
        /*emit_func_cpp=*/nullptr,
        [](const TargetDirective &td,
           const StageDirectiveEmitContext &ctx,
           std::vector<std::string> &chain_out) {
            if (td.var_name.empty() || ctx.target.has_gpu_feature() ||
                !ctx.target.has_feature(Target::SME2) || ctx.target.sme_streaming_vector_bits() <= 0) {
                return false;
            }
            if (td.var_name == "__outermost") {
                chain_out.emplace_back(".sme_streaming()");
                return true;
            }
            const auto [found, is_rvar] = ctx.lookup_dim(td.var_name);
            if (!found) {
                return false;
            }
            chain_out.push_back(".sme_streaming(" + ctx.var_ref(td.var_name, is_rvar) + ")");
            return true;
        },
        /*explain_func=*/nullptr,
        [](const TargetDirective &td, const DirectiveExplainContext &ctx) -> std::string {
            if (td.var_name.empty() || ctx.hw_model.caps.is_gpu) {
                return {};
            }
            int sme_bits = 0;
            if (const ComputeUnitSpec *sme_unit = ctx.hw_model.caps.find_unit("arm_sme2_streaming")) {
                sme_bits = sme_unit->vector_bits;
            }
            if (sme_bits <= 0 && td.int_value > 0) {
                sme_bits = td.int_value;
            }
            if (sme_bits <= 0) {
                return {};
            }
            return "SME2 streaming (" + std::to_string(sme_bits) + "-bit) on " + td.var_name;
        },
    });

    // 2. CUDA `.gpu_max_registers(DeviceAPI::CUDA, N)`
    handlers_.push_back(TargetDirectiveHandler{
        TargetDirectiveKind::CUDAMaxRegisters,
        "CUDAMaxRegisters",
        [](uint64_t mask) {
            return (mask & directive_bit(ScheduleDirective::GPUMaxRegisters)) != 0;
        },
        [](const HardwareCapabilities &) { return false; },
        [](const TargetDirective &td, bool, const HardwareCapabilities &caps) {
            return caps.supports_cuda_max_registers && td.int_value > 0;
        },
        [](Func &f, const TargetDirective &td, bool, const Target &target) {
            if (td.int_value > 0 && target.has_feature(Target::CUDA)) {
                f.gpu_max_registers(DeviceAPI::CUDA, td.int_value);
            }
        },
        /*apply_stage=*/nullptr,
        [](const TargetDirective &td,
           const FuncDirectiveEmitContext &ctx,
           std::vector<std::string> &chain_out) {
            if (td.int_value > 0 && ctx.target.has_feature(Target::CUDA)) {
                chain_out.push_back(".gpu_max_registers(::Halide::DeviceAPI::CUDA, " +
                                    std::to_string(td.int_value) + ")");
            }
        },
        /*emit_stage_cpp=*/nullptr,
        [](const TargetDirective &td, const DirectiveExplainContext &ctx) -> std::string {
            if (td.int_value > 0 && ctx.target.has_feature(Target::CUDA)) {
                return "Capped at " + std::to_string(td.int_value) +
                       " registers per thread to fit more threads on each SM.";
            }
            return {};
        },
        /*explain_stage=*/nullptr,
    });

    // 3. Cooperative Matrix / AMX `.store_in(MemoryType::Tile)`
    handlers_.push_back(TargetDirectiveHandler{
        TargetDirectiveKind::StoreInTile,
        "StoreInTile",
        [](uint64_t mask) {
            return (mask & directive_bit(ScheduleDirective::StoreIn)) != 0;
        },
        [](const HardwareCapabilities &) { return false; },
        [](const TargetDirective &, bool is_output, const HardwareCapabilities &) {
            return !is_output;
        },
        [](Func &f, const TargetDirective &, bool is_output, const Target &) {
            if (!is_output) {
                f.store_in(MemoryType::Tile);
            }
        },
        /*apply_stage=*/nullptr,
        [](const TargetDirective &,
           const FuncDirectiveEmitContext &ctx,
           std::vector<std::string> &chain_out) {
            if (!ctx.is_output) {
                chain_out.emplace_back(".store_in(MemoryType::Tile)");
            }
        },
        /*emit_stage_cpp=*/nullptr,
        // MemoryType::Tile phrase is emitted via `effective_memory_type` so it never duplicates.
        /*explain_func=*/nullptr,
        /*explain_stage=*/nullptr,
    });

    // 4. x86 VNNI / AMX `.split_storage(k, sko, ski, G).reorder_storage(ski, x, sko)`
    handlers_.push_back(TargetDirectiveHandler{
        TargetDirectiveKind::VNNISplitStorage,
        "VNNISplitStorage",
        [](uint64_t mask) {
            return (mask & directive_bit(ScheduleDirective::SplitStorage)) != 0 &&
                   (mask & directive_bit(ScheduleDirective::ReorderStorage)) != 0;
        },
        [](const HardwareCapabilities &) { return false; },
        [](const TargetDirective &td, bool is_output, const HardwareCapabilities &) {
            return !is_output && !td.var_name.empty() && td.int_value >= 2;
        },
        [](Func &f, const TargetDirective &td, bool is_output, const Target &) {
            if (!is_output && !td.var_name.empty() && td.int_value >= 2 &&
                f.args().size() >= 2 && func_has_storage_dim(f, td.var_name)) {
                Var pg_sko("pg_sko"), pg_ski("pg_ski");
                f.split_storage(Var(td.var_name), pg_sko, pg_ski, td.int_value)
                    .reorder_storage(pg_ski, f.args()[0], pg_sko);
            }
        },
        /*apply_stage=*/nullptr,
        [](const TargetDirective &td,
           const FuncDirectiveEmitContext &ctx,
           std::vector<std::string> &chain_out) {
            if (!ctx.is_output && !td.var_name.empty() && td.int_value >= 2 &&
                ctx.pure_args.size() >= 2 && ctx.has_storage_dim(td.var_name)) {
                const std::string sko = ctx.var_ref("pg_sko", false);
                const std::string ski = ctx.var_ref("pg_ski", false);
                const std::string k_ref = ctx.var_ref(td.var_name, false);
                const std::string x_ref = ctx.var_ref(ctx.pure_args[0], false);
                chain_out.push_back(".split_storage(" + k_ref + ", " + sko + ", " + ski + ", " +
                                    std::to_string(td.int_value) + ")");
                chain_out.push_back(".reorder_storage(" + ski + ", " + x_ref + ", " + sko + ")");
            }
        },
        /*emit_stage_cpp=*/nullptr,
        [](const TargetDirective &td, const DirectiveExplainContext &ctx) -> std::string {
            if (td.int_value >= 2 && !td.var_name.empty() && !ctx.node.is_output &&
                ctx.storage_args.size() >= 2 && storage_args_contain(ctx.storage_args, td.var_name)) {
                return "Storage along " + td.var_name + " packed into " +
                       std::to_string(td.int_value) + "-element VNNI/AMX blocks.";
            }
            return {};
        },
        /*explain_stage=*/nullptr,
    });
}

const TargetDirectiveRegistry &TargetDirectiveRegistry::instance() {
    static const TargetDirectiveRegistry reg;
    return reg;
}

const TargetDirectiveHandler *TargetDirectiveRegistry::find(TargetDirectiveKind kind) const {
    for (const TargetDirectiveHandler &h : handlers_) {
        if (h.kind == kind) {
            return &h;
        }
    }
    return nullptr;
}

bool TargetDirectiveRegistry::is_allowed(const TargetDirective &td, uint64_t allowed_mask) const {
    if (const TargetDirectiveHandler *h = find(td.kind)) {
        return h->is_allowed ? h->is_allowed(allowed_mask) : true;
    }
    return (allowed_mask & directive_bit(directive_for(td.kind))) != 0;
}

bool TargetDirectiveRegistry::is_profiler_incompatible(const TargetDirective &td,
                                                       const HardwareCapabilities &caps) const {
    if (const TargetDirectiveHandler *h = find(td.kind)) {
        return h->is_profiler_incompatible ? h->is_profiler_incompatible(caps) : false;
    }
    return false;
}

void TargetDirectiveRegistry::apply_func_directives(Func &f,
                                                    const FuncScheduleSpec &spec,
                                                    bool is_output,
                                                    const Target &target) const {
    int eff_max_regs = spec.gpu_max_registers;
    for (const TargetDirective &td : spec.target_directives) {
        if (td.kind == TargetDirectiveKind::CUDAMaxRegisters && td.int_value > 0) {
            eff_max_regs = td.int_value;
            continue;
        }
        if (const TargetDirectiveHandler *h = find(td.kind)) {
            if (h->apply_func) {
                h->apply_func(f, td, is_output, target);
            }
        }
    }
    if (eff_max_regs > 0) {
        if (const TargetDirectiveHandler *h = find(TargetDirectiveKind::CUDAMaxRegisters)) {
            if (h->apply_func) {
                h->apply_func(f, TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", eff_max_regs},
                              is_output, target);
            }
        }
    }
}

void TargetDirectiveRegistry::apply_stage_directives(Stage &stage,
                                                     const StageScheduleSpec &st,
                                                     const Target &target) const {
    bool applied_sme = false;
    if (!st.sme_streaming_var.empty()) {
        if (const TargetDirectiveHandler *h = find(TargetDirectiveKind::SMEStreaming)) {
            if (h->apply_stage) {
                h->apply_stage(stage, TargetDirective{TargetDirectiveKind::SMEStreaming, st.sme_streaming_var, 0},
                               target);
                applied_sme = true;
            }
        }
    }
    for (const TargetDirective &td : st.target_directives) {
        if (td.kind == TargetDirectiveKind::SMEStreaming && applied_sme) {
            continue;
        }
        if (const TargetDirectiveHandler *h = find(td.kind)) {
            if (h->apply_stage) {
                h->apply_stage(stage, td, target);
                if (td.kind == TargetDirectiveKind::SMEStreaming && !td.var_name.empty()) {
                    applied_sme = true;
                }
            }
        }
    }
}

void TargetDirectiveRegistry::emit_func_directives_cpp(const FuncScheduleSpec &spec,
                                                       const FuncDirectiveEmitContext &ctx,
                                                       std::vector<std::string> &chain_out) const {
    int eff_max_regs = spec.gpu_max_registers;
    for (const TargetDirective &td : spec.target_directives) {
        if (td.kind == TargetDirectiveKind::CUDAMaxRegisters && td.int_value > 0) {
            eff_max_regs = td.int_value;
            continue;
        }
        if (const TargetDirectiveHandler *h = find(td.kind)) {
            if (h->emit_func_cpp) {
                h->emit_func_cpp(td, ctx, chain_out);
            }
        }
    }
    if (eff_max_regs > 0) {
        if (const TargetDirectiveHandler *h = find(TargetDirectiveKind::CUDAMaxRegisters)) {
            if (h->emit_func_cpp) {
                h->emit_func_cpp(TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", eff_max_regs},
                                 ctx, chain_out);
            }
        }
    }
}

bool TargetDirectiveRegistry::emit_stage_directives_cpp(const StageScheduleSpec &st,
                                                        const StageDirectiveEmitContext &ctx,
                                                        std::vector<std::string> &chain_out) const {
    bool emitted_any = false;
    bool emitted_sme = false;
    if (!st.sme_streaming_var.empty()) {
        if (const TargetDirectiveHandler *h = find(TargetDirectiveKind::SMEStreaming)) {
            if (h->emit_stage_cpp &&
                h->emit_stage_cpp(TargetDirective{TargetDirectiveKind::SMEStreaming, st.sme_streaming_var, 0},
                                  ctx, chain_out)) {
                emitted_any = true;
                emitted_sme = true;
            }
        }
    }
    for (const TargetDirective &td : st.target_directives) {
        if (td.kind == TargetDirectiveKind::SMEStreaming && emitted_sme) {
            continue;
        }
        if (const TargetDirectiveHandler *h = find(td.kind)) {
            if (h->emit_stage_cpp && h->emit_stage_cpp(td, ctx, chain_out)) {
                emitted_any = true;
                if (td.kind == TargetDirectiveKind::SMEStreaming) {
                    emitted_sme = true;
                }
            }
        }
    }
    return emitted_any;
}

void TargetDirectiveRegistry::explain_func_directives(const DirectiveExplainContext &ctx,
                                                      std::vector<std::string> &parts_out) const {
    int eff_max_regs = ctx.spec.gpu_max_registers;
    for (const TargetDirective &td : ctx.spec.target_directives) {
        if (td.kind == TargetDirectiveKind::CUDAMaxRegisters && td.int_value > 0) {
            eff_max_regs = td.int_value;
            continue;
        }
        if (const TargetDirectiveHandler *h = find(td.kind)) {
            if (h->explain_func) {
                std::string s = h->explain_func(td, ctx);
                if (!s.empty()) {
                    parts_out.push_back(std::move(s));
                }
            }
        }
    }
    if (eff_max_regs > 0) {
        if (const TargetDirectiveHandler *h = find(TargetDirectiveKind::CUDAMaxRegisters)) {
            if (h->explain_func) {
                std::string s = h->explain_func(
                    TargetDirective{TargetDirectiveKind::CUDAMaxRegisters, "", eff_max_regs}, ctx);
                if (!s.empty()) {
                    parts_out.push_back(std::move(s));
                }
            }
        }
    }
}

void TargetDirectiveRegistry::explain_stage_directives(const StageScheduleSpec &st,
                                                       const DirectiveExplainContext &ctx,
                                                       std::vector<std::string> &facts_out) const {
    std::string eff_sme_var = st.sme_streaming_var;
    int eff_sme_bits = 0;
    for (const TargetDirective &td : st.target_directives) {
        if (td.kind == TargetDirectiveKind::SMEStreaming) {
            if (eff_sme_var.empty() && !td.var_name.empty()) {
                eff_sme_var = td.var_name;
            }
            if (eff_sme_bits <= 0 && td.int_value > 0) {
                eff_sme_bits = td.int_value;
            }
            continue;
        }
        if (const TargetDirectiveHandler *h = find(td.kind)) {
            if (h->explain_stage) {
                std::string s = h->explain_stage(td, ctx);
                if (!s.empty()) {
                    facts_out.push_back(std::move(s));
                }
            }
        }
    }
    if (!eff_sme_var.empty()) {
        if (const TargetDirectiveHandler *h = find(TargetDirectiveKind::SMEStreaming)) {
            if (h->explain_stage) {
                std::string s = h->explain_stage(
                    TargetDirective{TargetDirectiveKind::SMEStreaming, eff_sme_var, eff_sme_bits}, ctx);
                if (!s.empty()) {
                    facts_out.push_back(std::move(s));
                }
            }
        }
    }
}

MemoryType TargetDirectiveRegistry::effective_memory_type(const FuncScheduleSpec &spec) const {
    if (spec.memory_type != MemoryType::Auto) {
        return spec.memory_type;
    }
    for (const TargetDirective &td : spec.target_directives) {
        if (td.kind == TargetDirectiveKind::StoreInTile) {
            return MemoryType::Tile;
        }
    }
    return spec.memory_type;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
