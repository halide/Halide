#include <memory>

#include "CanonicalizeGPUVars.h"
#include "Closure.h"
#include "CodeGen_D3D12Compute_Dev.h"
#include "CodeGen_GPU_Dev.h"
#include "CodeGen_Metal_Dev.h"
#include "CodeGen_OpenCL_Dev.h"
#include "CodeGen_PTX_Dev.h"
#include "CodeGen_TileIR_Dev.h"
#include "CodeGen_Vulkan_Dev.h"
#include "CodeGen_WebGPU_Dev.h"
#include "ExprUsesVar.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "InjectHostDevBufferCopies.h"
#include "ModulusRemainder.h"
#include "OffloadGPULoops.h"
#include "Scope.h"
#include "Simplify.h"
#include "Util.h"

namespace Halide {
namespace Internal {

using std::map;
using std::string;
using std::unique_ptr;
using std::vector;

namespace {

// Sniff the contents of a kernel to extracts the bounds of all the
// thread indices (so we know how many threads to launch), and the
// amount of shared memory to allocate.
class ExtractBounds : public IRVisitor {
public:
    Expr num_threads[3];
    Expr num_blocks[3];
    Expr shared_mem_size;

    ExtractBounds()
        : shared_mem_size(0) {
        for (int i = 0; i < 3; i++) {
            num_threads[i] = num_blocks[i] = 1;
        }
    }

protected:
    bool found_shared = false;

    using IRVisitor::visit;

    void visit(const For *op) override {
        if (is_gpu(op->for_type)) {
            internal_assert(is_const_zero(op->min));
        }

        // Only count loops whose for_type is GPU-parallel (GPUThread/
        // GPULane/GPUBlock) or Vectorized. For the CUDATileIR backend,
        // thread loops are remapped to Vectorized. Halide's vectorizer
        // may fall back to Serial for loops that can't be vectorized
        // (e.g. around atomics); those should NOT contribute to the
        // launch thread count even though the loop name still has a
        // thread_id_* suffix.
        bool is_thread_like = op->for_type == ForType::GPUThread ||
                              op->for_type == ForType::GPULane ||
                              op->for_type == ForType::Vectorized;
        bool is_block_like = op->for_type == ForType::GPUBlock;

        for (int i = 0; i < 3; i++) {
            if (is_thread_like && ends_with(op->name, gpu_thread_name(i))) {
                num_threads[i] = simplify(op->extent());
            }
            if (is_block_like && ends_with(op->name, gpu_block_name(i))) {
                num_blocks[i] = simplify(op->extent());
            }
        }

        op->body.accept(this);
    }


    void visit(const LetStmt *op) override {
        if (expr_uses_var(shared_mem_size, op->name)) {
            shared_mem_size = Let::make(op->name, op->value, shared_mem_size);
        }
        op->body.accept(this);
    }

    void visit(const Allocate *allocate) override {
        user_assert(!allocate->new_expr.defined()) << "Allocate node inside GPU kernel has custom new expression.\n"
                                                   << "(Memoization is not supported inside GPU kernels at present.)\n";

        if (is_gpu_shared(allocate->memory_type)) {
            internal_assert(allocate->extents.size() == 1);
            shared_mem_size += allocate->extents[0] * allocate->type.bytes();
            found_shared = true;
        }
        allocate->body.accept(this);
    }
};

class InjectGpuOffload : public IRMutator {
protected:
    /** Child code generator for device kernels. */
    map<DeviceAPI, unique_ptr<CodeGen_GPU_Dev>> cgdev;

    map<string, bool> state_needed;

    const Target &target;
    const std::map<std::string, Function> &env;

    Expr get_state_var(const string &name) {
        // Expr v = Variable::make(type_of<void *>(), name);
        state_needed[name] = true;
        return Load::make(type_of<void *>(), name, 0);
    }

    Expr make_state_var(const string &name) {
        auto storage = Buffer<void *>::make_scalar(name + "_buf");
        storage() = nullptr;
        Expr buf = Variable::make(type_of<halide_buffer_t *>(), storage.name() + ".buffer", storage);
        return Call::make(Handle(), Call::buffer_get_host, {buf}, Call::Extern);
    }

    // Create a Buffer containing the given vector, and return an
    // expression for a pointer to the first element.
    Expr make_buffer_ptr(const vector<char> &data, const string &name) {
        Buffer<uint8_t> code((int)data.size(), name);
        memcpy(code.data(), data.data(), (int)data.size());
        Expr buf = Variable::make(type_of<halide_buffer_t *>(), name + ".buffer", code);
        return Call::make(Handle(), Call::buffer_get_host, {buf}, Call::Extern);
    }

    using IRMutator::visit;

    Stmt visit(const For *loop) override {
        if (!is_gpu(loop->for_type)) {
            return IRMutator::visit(loop);
        }

        // We're in the loop over outermost block dimension
        debug(2) << "Kernel launch: " << loop->name << "\n";

        internal_assert(loop->device_api != DeviceAPI::Default_GPU)
            << "A concrete device API should have been selected before codegen.";

        ExtractBounds bounds;
        bounds(loop);
        if (loop->device_api == DeviceAPI::CUDATileIR) {
            // CUDATileIR maps each tile-op lane to SIMD-within-a-thread;
            // we launch one thread per block regardless of what
            // ExtractBounds found from thread_id_* loop names (which may
            // be stale for serial loops left behind after vectorization).
            // TODO: kernels that use tensor-core ops need more threads;
            // tileiras embeds REQNTID in the kernel ELF — reading that
            // at launch time is the right fix. cuFuncGetAttribute with
            // MAX_THREADS_PER_BLOCK does NOT report REQNTID — it reports
            // the device soft-max instead.
            for (int i = 0; i < 3; i++) {
                bounds.num_threads[i] = 1;
            }
        }
        debug(2) << "Kernel bounds: ("
                 << bounds.num_threads[0] << ", "
                 << bounds.num_threads[1] << ", "
                 << bounds.num_threads[2] << ") threads, ("
                 << bounds.num_blocks[0] << ", "
                 << bounds.num_blocks[1] << ", "
                 << bounds.num_blocks[2] << ") blocks\n";

        // compute a closure over the state passed into the kernel
        HostClosure c;
        c.include(loop->body, loop->name);

        // Determine the arguments that must be passed into the halide function
        vector<DeviceArgument> closure_args = c.arguments();

        // Sort the args by the size of the underlying type. This is
        // helpful for avoiding struct-packing ambiguities in metal,
        // which passes the scalar args as a struct.
        sort(closure_args.begin(), closure_args.end(),
             [](const DeviceArgument &a, const DeviceArgument &b) {
                 if (a.is_buffer == b.is_buffer) {
                     return a.type.bits() > b.type.bits();
                 } else {
                     // Ensure that buffer arguments come first:
                     // for some GPU systems, the
                     // legal indices for buffer args are much
                     // more restrictive than for scalar args,
                     // and scalar args can be 'grown' by
                     // LICM. Putting buffers first makes it much
                     // more likely we won't fail on some
                     // hardware.
                     return a.is_buffer > b.is_buffer;
                 }
             });

        // compile the kernel
        string kernel_name = c_print_name(unique_name("kernel_" + loop->name));

        // The loop the kernel is made from is named after the Func it came
        // from, so the schedule that asked for per-kernel resource limits can
        // be found again here, where the kernel is handed to the backend.
        int max_registers = 0;
        int min_resident_blocks = 0;
        {
            const std::string &n = loop->name;
            for (size_t i = 0; i + 2 < n.size(); i++) {
                if (n[i] == '.' && n[i + 1] == 's' && isdigit(n[i + 2])) {
                    auto it = env.find(n.substr(0, i));
                    if (it != env.end()) {
                        max_registers = it->second.schedule().gpu_max_registers();
                        min_resident_blocks = it->second.schedule().gpu_min_resident_blocks();
                    }
                    break;
                }
            }
        }

        CodeGen_GPU_Dev *gpu_codegen = cgdev[loop->device_api].get();
        user_assert(gpu_codegen != nullptr)
            << "Loop is scheduled on device " << loop->device_api
            << " which does not appear in target " << target.to_string() << "\n";
        gpu_codegen->set_kernel_max_registers(max_registers);
        gpu_codegen->set_kernel_min_resident_blocks(min_resident_blocks);
        gpu_codegen->add_kernel(loop, kernel_name, closure_args);

        // get the actual name of the generated kernel for this loop
        kernel_name = gpu_codegen->get_current_kernel_name();
        debug(2) << "Compiled launch to kernel \"" << kernel_name << "\"\n";

        bool runtime_run_takes_types = gpu_codegen->kernel_run_takes_types();
        Type target_size_t_type = target.bits == 32 ? Int(32) : Int(64);

        vector<Expr> args, arg_types_or_sizes, arg_is_buffer;
        for (const DeviceArgument &i : closure_args) {
            Expr val;
            Type runtime_arg_type = i.type;
            if (i.is_buffer) {
                val = Variable::make(Handle(), i.name + ".buffer");
            } else {
                val = Variable::make(i.type, i.name);
                runtime_arg_type = gpu_codegen->kernel_run_scalar_arg_type(i.type);
                if (runtime_arg_type != i.type) {
                    val = cast(runtime_arg_type, val);
                }
                val = Call::make(type_of<void *>(), Call::make_struct, {val}, Call::Intrinsic);
            }
            args.emplace_back(val);

            if (runtime_run_takes_types) {
                arg_types_or_sizes.emplace_back(runtime_arg_type.to_abi());
            } else {
                arg_types_or_sizes.emplace_back(cast(target_size_t_type, i.is_buffer ? 8 : runtime_arg_type.bytes()));
            }

            arg_is_buffer.emplace_back(make_const(UInt(8), (int)i.is_buffer));
        }

        // nullptr-terminate the lists
        args.emplace_back(reinterpret(Handle(), make_zero(UInt(64))));
        if (runtime_run_takes_types) {
            internal_assert(sizeof(halide_type_t) == sizeof(uint32_t));
            arg_types_or_sizes.emplace_back(make_zero(UInt(32)));
        } else {
            arg_types_or_sizes.emplace_back(cast(target_size_t_type, 0));
        }
        arg_is_buffer.emplace_back(make_zero(UInt(8)));

        debug(3) << "bounds.num_blocks[0] = " << bounds.num_blocks[0] << "\n";
        debug(3) << "bounds.num_blocks[1] = " << bounds.num_blocks[1] << "\n";
        debug(3) << "bounds.num_blocks[2] = " << bounds.num_blocks[2] << "\n";
        debug(3) << "bounds.num_threads[0] = " << bounds.num_threads[0] << "\n";
        debug(3) << "bounds.num_threads[1] = " << bounds.num_threads[1] << "\n";
        debug(3) << "bounds.num_threads[2] = " << bounds.num_threads[2] << "\n";

        string api_unique_name = gpu_codegen->api_unique_name();
        vector<Expr> run_args = {
            get_state_var(api_unique_name),
            kernel_name,
            Expr(bounds.num_blocks[0]),
            Expr(bounds.num_blocks[1]),
            Expr(bounds.num_blocks[2]),
            Expr(bounds.num_threads[0]),
            Expr(bounds.num_threads[1]),
            Expr(bounds.num_threads[2]),
            Expr(bounds.shared_mem_size),
            Call::make(Handle(), Call::make_struct, arg_types_or_sizes, Call::Intrinsic),
            Call::make(Handle(), Call::make_struct, args, Call::Intrinsic),
            Call::make(Handle(), Call::make_struct, arg_is_buffer, Call::Intrinsic),
        };
        Stmt run_and_assert = call_extern_and_assert("halide_" + api_unique_name + "_run", run_args);
        if (target.has_feature(Target::Profile) || target.has_feature(Target::ProfileByTimer)) {
            Expr device_interface = make_device_interface_call(loop->device_api, MemoryType::Auto);
            Stmt sync_and_assert = call_extern_and_assert("halide_device_sync_global", {device_interface});
            return Block::make(run_and_assert, sync_and_assert);
        }
        return run_and_assert;
    }

public:
    InjectGpuOffload(const Target &target, bool any_strict_float,
                     const std::map<std::string, Function> &env)
        : target(target), env(env) {
        Target device_target = target;
        // For the GPU target we just want to pass the flags, to avoid the
        // generated kernel code unintentionally having any dependence on the
        // host arch or os.
        device_target.os = Target::OSUnknown;
        device_target.arch = Target::ArchUnknown;
        if (target.has_feature(Target::CUDA) && !target.has_feature(Target::CUDATileIR)) {
            cgdev[DeviceAPI::CUDA] = new_CodeGen_PTX_Dev(device_target);
        }
        if (target.has_feature(Target::OpenCL)) {
            cgdev[DeviceAPI::OpenCL] = new_CodeGen_OpenCL_Dev(device_target);
        }
        if (target.has_feature(Target::Metal)) {
            cgdev[DeviceAPI::Metal] = new_CodeGen_Metal_Dev(device_target);
        }
        if (target.has_feature(Target::D3D12Compute)) {
            cgdev[DeviceAPI::D3D12Compute] = new_CodeGen_D3D12Compute_Dev(device_target);
        }
        if (target.has_feature(Target::Vulkan)) {
            cgdev[DeviceAPI::Vulkan] = new_CodeGen_Vulkan_Dev(device_target);
        }
        if (target.has_feature(Target::WebGPU)) {
            cgdev[DeviceAPI::WebGPU] = new_CodeGen_WebGPU_Dev(device_target);
        }
        if (target.has_feature(Target::CUDATileIR)) {
            cgdev[DeviceAPI::CUDATileIR] = new_CodeGen_TileIR_Dev(device_target);
        }

        for (auto &i : cgdev) {
            i.second->set_any_strict_float(any_strict_float);
        }

        internal_assert(!cgdev.empty()) << "Requested unknown GPU target: " << target.to_string() << "\n";
    }

    Stmt inject(const Stmt &s) {
        // Create a new module for all of the kernels we find in this function.
        for (auto &i : cgdev) {
            i.second->init_module();
        }

        Stmt result = mutate(s);

        for (auto &i : cgdev) {
            string api_unique_name = i.second->api_unique_name();

            // If the module state for this API/function did not get created, there were
            // no kernels using this API.
            if (!state_needed[api_unique_name]) {
                continue;
            }
            Expr state_ptr = make_state_var(api_unique_name);
            Expr state_ptr_var = Variable::make(type_of<void *>(), api_unique_name);

            debug(2) << "Generating init_kernels for " << api_unique_name << "\n";
            vector<char> kernel_src = i.second->compile_to_src();
            Expr kernel_src_buf = make_buffer_ptr(kernel_src, api_unique_name + "_gpu_source_kernels");

            string init_kernels_name = "halide_" + api_unique_name + "_initialize_kernels";
            vector<Expr> init_args = {state_ptr_var, kernel_src_buf, Expr((int)kernel_src.size())};
            Stmt init_kernels = call_extern_and_assert(init_kernels_name, init_args);

            string destructor_name = "halide_" + api_unique_name + "_finalize_kernels";
            vector<Expr> finalize_args = {Expr(destructor_name), get_state_var(api_unique_name)};
            Stmt register_destructor = Evaluate::make(
                Call::make(Handle(), Call::register_destructor, finalize_args, Call::Intrinsic));

            result = LetStmt::make(api_unique_name, state_ptr, Block::make({init_kernels, register_destructor, result}));
        }
        return result;
    }
};

// Fold the aliasing allocations left behind by GPU allocation fusing back into
// direct offset accesses of their backing allocation, and drop the aliasing
// Allocate nodes. This reproduces the flat representation the device code
// generators expect, and runs just before them so that everything upstream
// (the profiler, the conceptual stmt) still sees per-Func allocation names.
class FlattenAliasedAllocations : public IRMutator {
    using IRMutator::visit;

    struct Alias {
        std::string backing;
        Expr offset;
    };
    Scope<Alias> aliases;

    Stmt visit(const Allocate *op) override {
        // offset_pointer is a (non-pure) Intrinsic specifically so CSE/LICM
        // won't lift it out of new_expr, so it's still a direct call here.
        const Call *c = op->new_expr.defined() ? op->new_expr.as<Call>() : nullptr;
        if (c && c->is_intrinsic(Call::offset_pointer)) {
            const Variable *base = c->args[0].as<Variable>();
            internal_assert(base) << "offset_pointer base must be a Variable\n";
            ScopedBinding<Alias> bind(aliases, op->name, Alias{base->name, c->args[1]});
            return mutate(op->body);
        }
        return IRMutator::visit(op);
    }

    Stmt visit(const Free *op) override {
        if (aliases.contains(op->name)) {
            return Evaluate::make(0);
        }
        return IRMutator::visit(op);
    }

    // Adding the offset into the backing allocation shifts the index, so the
    // load/store alignment relative to the backing base must be recomputed from
    // the original alignment and the alignment of the offset.
    ModulusRemainder shift_alignment(const ModulusRemainder &alignment, const Expr &offset) {
        return alignment + modulus_remainder(offset);
    }

    // Shift an index into the backing allocation by the offset. Nothing
    // simplifies the result, so add the offset to the base of a ramp rather
    // than adding a broadcast to it: the device code generators only emit a
    // dense vector load or store for an index that is a Ramp.
    static Expr shift_index(const Expr &index, const Expr &offset) {
        if (const Ramp *r = index.as<Ramp>()) {
            return Ramp::make(shift_index(r->base, offset), r->stride, r->lanes);
        }
        return index + offset;
    }

    Expr visit(const Load *op) override {
        if (aliases.contains(op->name)) {
            const Alias &a = aliases.get(op->name);
            return Load::make(op->type, a.backing, shift_index(mutate(op->index), a.offset),
                              op->image, op->param, mutate(op->predicate),
                              shift_alignment(op->alignment, a.offset), false);
        }
        return IRMutator::visit(op);
    }

    Stmt visit(const Store *op) override {
        if (aliases.contains(op->name)) {
            const Alias &a = aliases.get(op->name);
            return Store::make(a.backing, mutate(op->value), shift_index(mutate(op->index), a.offset),
                               op->param, mutate(op->predicate),
                               shift_alignment(op->alignment, a.offset), false);
        }
        return IRMutator::visit(op);
    }
};

}  // namespace

Stmt inject_gpu_offload(const Stmt &s, const Target &host_target, bool any_strict_float,
                        const std::map<std::string, Function> &env) {
    Stmt flattened = FlattenAliasedAllocations()(s);
    return InjectGpuOffload(host_target, any_strict_float, env).inject(flattened);
}

}  // namespace Internal
}  // namespace Halide
