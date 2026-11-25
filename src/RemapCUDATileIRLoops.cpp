#include "RemapCUDATileIRLoops.h"

#include "IRMutator.h"
#include "IROperator.h"
#include "PromoteGPURegisters.h"
#include "Simplify.h"
#include "Util.h"

namespace Halide {
namespace Internal {

namespace {

class RemapCUDATileIRLoops : public IRMutator {
    using IRMutator::visit;

    bool in_cuda_tile_ir = false;
    bool in_threads = false;

    Stmt visit(const For *op) override {
        ScopedValue<bool> save(in_cuda_tile_ir,
                               in_cuda_tile_ir || op->device_api == DeviceAPI::CUDATileIR);
        if (in_cuda_tile_ir &&
            (op->for_type == ForType::GPUThread || op->for_type == ForType::GPULane)) {
            ScopedValue<bool> save_threads(in_threads, true);
            return remap_thread_loop(op);
        }
        return IRMutator::visit(op);
    }

    Stmt visit(const Allocate *op) override {
        // Tile IR has no shared memory. Let FuseGPUThreadLoops place these
        // as it does allocations inside thread loops: in registers if
        // constant-sized, otherwise in a per-block slice of a heap
        // allocation. Nor does it have per-thread or per-warp registers, so
        // only the allocations that promote_gpu_registers gives per-thread
        // registers to stay in Register memory. That has to be decided here,
        // while the loops over threads can still be seen.
        if (in_cuda_tile_ir &&
            (is_gpu_shared(op->memory_type) ||
             (op->memory_type == MemoryType::Register &&
              !holds_thread_registers(op, in_threads)))) {
            Stmt body = mutate(op->body);
            return Allocate::make(op->name, op->type, MemoryType::Auto,
                                  op->extents, op->condition, body,
                                  op->new_expr, op->free_function,
                                  op->padding);
        }
        return IRMutator::visit(op);
    }

    Stmt remap_thread_loop(const For *op) {
        Stmt body = mutate(op->body);
        auto extent = as_const_int(simplify(op->extent()));
        if (!extent || *extent == 1) {
            // Loops of one iteration or non-constant extent stay serial; the
            // Tile IR codegen emits a ForOp.
            return For::make(op->name, op->min, op->max,
                             ForType::Serial, op->partition_policy,
                             op->device_api, body);
        }

        // Tile IR requires all tile dimensions to be powers of two, so pad
        // the loop and guard the body.
        Expr max = op->max;
        if (!is_power_of_two(*extent)) {
            max = op->min + (int)(next_power_of_two(*extent) - 1);
            body = IfThenElse::make(Variable::make(Int(32), op->name) <= op->max, body);
        }

        return For::make(op->name, op->min, max,
                         ForType::Vectorized, op->partition_policy,
                         op->device_api, body);
    }
};

}  // namespace

Stmt remap_cuda_tile_ir_loops(const Stmt &s) {
    return RemapCUDATileIRLoops()(s);
}

}  // namespace Internal
}  // namespace Halide
