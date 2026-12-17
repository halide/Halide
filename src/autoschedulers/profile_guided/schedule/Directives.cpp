#include "schedule/Directives.h"

#include "analysis/Analyzer.h"

#include <algorithm>
#include <string>
#include <utility>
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
        [](Stage &stage,
           const TargetDirective &td,
           const Target &target,
           int target_handle,
           int stage_index,
           ScheduleExecutionLog *exec_log) {
            if (td.var_name.empty() || target.has_gpu_feature() ||
                !target.has_feature(Target::SME2) || target.sme_streaming_vector_bits() <= 0) {
                return;
            }
            if (td.var_name == "__outermost") {
                stage.sme_streaming(Var::outermost());
                if (exec_log != nullptr && target_handle >= 0) {
                    RecordedScheduleOp op;
                    op.pass = ScheduleOpPass::StageAndGuard;
                    op.kind = ScheduleOpKind::SMEStreaming;
                    op.target_handle = target_handle;
                    op.stage_index = stage_index;
                    op.op = "SMEStreaming";
                    op.detail = "__outermost";
                    exec_log->push(std::move(op));
                }
            } else if (const Dim *sd = find_stage_dim_entry(stage, td.var_name)) {
                stage.sme_streaming(sd->is_rvar() ? VarOrRVar(RVar(td.var_name)) : VarOrRVar(Var(td.var_name)));
                if (exec_log != nullptr && target_handle >= 0) {
                    RecordedScheduleOp op;
                    op.pass = ScheduleOpPass::StageAndGuard;
                    op.kind = ScheduleOpKind::SMEStreaming;
                    op.target_handle = target_handle;
                    op.stage_index = stage_index;
                    op.vars.push_back(LoggedVarRef::named(td.var_name, sd->is_rvar()));
                    op.op = "SMEStreaming";
                    op.detail = td.var_name;
                    exec_log->push(std::move(op));
                }
            }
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
        [](Func &f,
           const TargetDirective &td,
           bool,
           const Target &target,
           int func_handle,
           ScheduleExecutionLog *exec_log) {
            if (td.int_value > 0 && target.has_feature(Target::CUDA)) {
                f.gpu_max_registers(DeviceAPI::CUDA, td.int_value);
                if (exec_log != nullptr && func_handle >= 0) {
                    RecordedScheduleOp op;
                    op.pass = ScheduleOpPass::StageAndGuard;
                    op.kind = ScheduleOpKind::GPUMaxRegisters;
                    op.func_name = f.name();
                    op.target_handle = func_handle;
                    op.stage_index = -1;
                    op.int_val = td.int_value;
                    op.op = "CUDAMaxRegisters";
                    exec_log->push(std::move(op));
                }
            }
        },
        /*apply_stage=*/nullptr,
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
        [](Func &f,
           const TargetDirective &,
           bool is_output,
           const Target &,
           int func_handle,
           ScheduleExecutionLog *exec_log) {
            if (!is_output) {
                f.store_in(MemoryType::Tile);
                if (exec_log != nullptr && func_handle >= 0) {
                    RecordedScheduleOp op;
                    op.pass = ScheduleOpPass::StageAndGuard;
                    op.kind = ScheduleOpKind::StoreIn;
                    op.func_name = f.name();
                    op.target_handle = func_handle;
                    op.stage_index = -1;
                    op.mem_type = MemoryType::Tile;
                    op.op = "StoreInTile";
                    exec_log->push(std::move(op));
                }
            }
        },
        /*apply_stage=*/nullptr,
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
        [](Func &f,
           const TargetDirective &td,
           bool is_output,
           const Target &,
           int func_handle,
           ScheduleExecutionLog *exec_log) {
            if (!is_output && !td.var_name.empty() && td.int_value >= 2 &&
                f.args().size() >= 2 && func_has_storage_dim(f, td.var_name)) {
                Var pg_sko("pg_sko"), pg_ski("pg_ski");
                f.split_storage(Var(td.var_name), pg_sko, pg_ski, td.int_value)
                    .reorder_storage(pg_ski, f.args()[0], pg_sko);
                if (exec_log != nullptr && func_handle >= 0) {
                    RecordedScheduleOp sp_op;
                    sp_op.pass = ScheduleOpPass::StageAndGuard;
                    sp_op.kind = ScheduleOpKind::SplitStorage;
                    sp_op.func_name = f.name();
                    sp_op.target_handle = func_handle;
                    sp_op.stage_index = -1;
                    sp_op.vars = {LoggedVarRef::named(td.var_name, false),
                                  LoggedVarRef::named("pg_sko", false),
                                  LoggedVarRef::named("pg_ski", false)};
                    sp_op.int_val = td.int_value;
                    sp_op.op = "VNNISplitStorage";
                    exec_log->push(std::move(sp_op));

                    RecordedScheduleOp ro_op;
                    ro_op.pass = ScheduleOpPass::StageAndGuard;
                    ro_op.kind = ScheduleOpKind::ReorderStorage;
                    ro_op.func_name = f.name();
                    ro_op.target_handle = func_handle;
                    ro_op.stage_index = -1;
                    ro_op.vars = {LoggedVarRef::named("pg_ski", false),
                                  LoggedVarRef::named(f.args()[0].name(), false),
                                  LoggedVarRef::named("pg_sko", false)};
                    ro_op.op = "reorder_storage";
                    exec_log->push(std::move(ro_op));
                }
            }
        },
        /*apply_stage=*/nullptr,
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
                                                    const Target &target,
                                                    int func_handle,
                                                    ScheduleExecutionLog *exec_log) const {
    for (const TargetDirective &td : spec.target_directives) {
        const TargetDirectiveHandler *h = find(td.kind);
        if (h != nullptr && h->apply_func) {
            h->apply_func(f, td, is_output, target, func_handle, exec_log);
        }
    }
}

void TargetDirectiveRegistry::apply_stage_directives(Stage &stage,
                                                     const StageScheduleSpec &st,
                                                     const Target &target,
                                                     int target_handle,
                                                     int stage_index,
                                                     ScheduleExecutionLog *exec_log) const {
    for (const TargetDirective &td : st.target_directives) {
        const TargetDirectiveHandler *h = find(td.kind);
        if (h != nullptr && h->apply_stage) {
            h->apply_stage(stage, td, target, target_handle, stage_index, exec_log);
        }
    }
}

void TargetDirectiveRegistry::explain_func_directives(const DirectiveExplainContext &ctx,
                                                      std::vector<std::string> &parts_out) const {
    for (const TargetDirective &td : ctx.spec.target_directives) {
        const TargetDirectiveHandler *h = find(td.kind);
        if (h != nullptr && h->explain_func) {
            std::string s = h->explain_func(td, ctx);
            if (!s.empty()) {
                parts_out.push_back(std::move(s));
            }
        }
    }
}

void TargetDirectiveRegistry::explain_stage_directives(const StageScheduleSpec &st,
                                                       const DirectiveExplainContext &ctx,
                                                       std::vector<std::string> &facts_out) const {
    for (const TargetDirective &td : st.target_directives) {
        const TargetDirectiveHandler *h = find(td.kind);
        if (h != nullptr && h->explain_stage) {
            std::string s = h->explain_stage(td, ctx);
            if (!s.empty()) {
                facts_out.push_back(std::move(s));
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
