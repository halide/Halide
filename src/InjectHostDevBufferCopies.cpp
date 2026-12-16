#include "InjectHostDevBufferCopies.h"

#include "CodeGen_GPU_Dev.h"
#include "Debug.h"
#include "ExternFuncArgument.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRPrinter.h"
#include "Simplify.h"
#include "Substitute.h"

#include <map>
#include <utility>

namespace Halide {
namespace Internal {

using std::set;
using std::string;
using std::vector;

Stmt call_extern_and_assert(const string &name, const vector<Expr> &args) {
    Expr call = Call::make(Int(32), name, args, Call::Extern);
    string call_result_name = unique_name(name + "_result");
    Expr call_result_var = Variable::make(Int(32), call_result_name);
    return LetStmt::make(call_result_name, call,
                         AssertStmt::make(EQ::make(call_result_var, 0), call_result_var));
}

namespace {

class FindBufferUsage : public IRVisitor {
protected:
    using IRVisitor::visit;

    void visit(const Load *op) override {
        IRVisitor::visit(op);
        if (op->name == buffer) {
            devices_touched.insert(current_device_api);
        }
    }

    void visit(const Store *op) override {
        IRVisitor::visit(op);
        if (op->name == buffer) {
            devices_touched.insert(current_device_api);
            devices_writing.insert(current_device_api);
        }
    }

    bool is_buffer_var(const Expr &e) {
        const Variable *var = e.as<Variable>();
        return var && (var->name == buffer + ".buffer");
    }

    void visit(const Call *op) override {
        if (op->is_intrinsic(Call::image_load)) {
            internal_assert(!op->args.empty());
            if (is_buffer_var(op->args[1])) {
                devices_touched.insert(current_device_api);
            }
            for (size_t i = 0; i < op->args.size(); i++) {
                if (i == 1) {
                    continue;
                }
                op->args[i].accept(this);
            }
        } else if (op->is_intrinsic(Call::image_store)) {
            internal_assert(!op->args.empty());
            if (is_buffer_var(op->args[1])) {
                devices_touched.insert(current_device_api);
                devices_writing.insert(current_device_api);
            }
            for (size_t i = 0; i < op->args.size(); i++) {
                if (i == 1) {
                    continue;
                }
                op->args[i].accept(this);
            }
        } else if (op->is_intrinsic(Call::debug_to_file)) {
            internal_assert(op->args.size() == 2);
            if (is_buffer_var(op->args[1])) {
                devices_touched.insert(current_device_api);
                devices_writing.insert(current_device_api);
            }
        } else if (op->is_extern() && op->func.defined()) {
            // This is a call to an extern stage
            Function f(op->func);

            internal_assert((f.extern_arguments().size() + f.outputs()) == op->args.size())
                << "Mismatch between args size and extern_arguments size in call to "
                << op->name << "\n";

            // Check each buffer arg
            for (size_t i = 0; i < op->args.size(); i++) {
                if (is_buffer_var(op->args[i])) {
                    DeviceAPI extern_device_api = f.extern_function_device_api();
                    devices_touched_by_extern.insert(extern_device_api);
                    if (i >= f.extern_arguments().size()) {
                        // An output. The extern stage is responsible
                        // for dealing with any device transitions for
                        // inputs.
                        devices_touched.insert(extern_device_api);
                        devices_writing.insert(extern_device_api);
                    }
                } else {
                    op->args[i].accept(this);
                }
            }
        } else {
            IRVisitor::visit(op);
        }
    }

    void visit(const For *op) override {
        internal_assert(op->device_api != DeviceAPI::Default_GPU)
            << "A GPU API should have been selected by this stage in lowering\n";
        DeviceAPI old = current_device_api;
        if (op->device_api != DeviceAPI::None) {
            // In the context of device buffer, we treat SMEStreaming as Host.
            if (op->device_api == DeviceAPI::SMEStreaming) {
                current_device_api = DeviceAPI::Host;
            } else {
                current_device_api = op->device_api;
            }
        }
        IRVisitor::visit(op);
        current_device_api = old;
    }

    string buffer;
    DeviceAPI current_device_api;

public:
    std::set<DeviceAPI> devices_writing, devices_touched;
    // Any buffer passed to an extern stage may have had its dirty
    // bits and device allocation messed with.
    std::set<DeviceAPI> devices_touched_by_extern;

    FindBufferUsage(const std::string &buf, DeviceAPI d)
        : buffer(buf), current_device_api(d) {
    }
};

// Inject the device copies, mallocs, and dirty flag setting for a
// single allocation. Sticks to the same loop level as the original
// allocation and treats the stmt as a serial sequence of leaf
// stmts. We walk this sequence of leaves, tracking what we know about
// the buffer as we go, sniffing usage within each leaf using
// FindBufferUsage, and injecting device buffer logic as needed.
class InjectBufferCopiesForSingleBuffer : public IRMutator {
protected:
    using IRMutator::visit;

    // The buffer being managed
    const string buffer;

    const bool is_external;

    MemoryType memory_type;

    // The alignment the buffer's device pointer must be checked to have
    // whenever it gets a device allocation, or zero for none.
    int device_alignment;

    enum FlagState {
        Unknown,
        False,
        True
    };

    struct State {
        // What do we know about the dirty flags and the existence of a device allocation?
        FlagState device_dirty = Unknown, host_dirty = Unknown, device_allocation_exists = Unknown;

        // If it exists on a known device API, which device does it exist
        // on? Meaningless if device_allocation_exists is not True.
        DeviceAPI current_device = DeviceAPI::None;

        void union_with(const State &other) {
            if (device_dirty != other.device_dirty) {
                device_dirty = Unknown;
            }
            if (host_dirty != other.host_dirty) {
                host_dirty = Unknown;
            }
            if (device_allocation_exists != other.device_allocation_exists ||
                other.current_device != current_device) {
                device_allocation_exists = Unknown;
                current_device = DeviceAPI::None;
            }
        }
    } state;

    Expr buffer_var() {
        return Variable::make(type_of<struct halide_buffer_t *>(), buffer + ".buffer");
    }

    Stmt make_device_malloc(DeviceAPI target_device_api) {
        Expr device_interface = make_device_interface_call(target_device_api, memory_type);
        Stmt device_malloc = call_extern_and_assert("halide_device_malloc",
                                                    {buffer_var(), device_interface});
        return device_malloc;
    }

    // Check the device pointer's alignment after a call that may have given
    // the buffer a new device allocation.
    void push_device_alignment_check(vector<Stmt> &stmts) {
        if (device_alignment) {
            stmts.push_back(call_extern_and_assert("halide_device_check_alignment",
                                                   {buffer_var(), StringImm::make(buffer), device_alignment}));
        }
    }

    Stmt make_copy_to_host() {
        return call_extern_and_assert("halide_copy_to_host", {buffer_var()});
    }

    Stmt make_copy_to_device(DeviceAPI target_device_api) {
        Expr device_interface = make_device_interface_call(target_device_api, memory_type);
        return call_extern_and_assert("halide_copy_to_device", {buffer_var(), device_interface});
    }

    Stmt make_host_dirty() {
        return Evaluate::make(Call::make(Int(32), Call::buffer_set_host_dirty,
                                         {buffer_var(), const_true()}, Call::Extern));
    }

    Stmt make_device_dirty() {
        return Evaluate::make(Call::make(Int(32), Call::buffer_set_device_dirty,
                                         {buffer_var(), const_true()}, Call::Extern));
    }

    Stmt make_device_free() {
        return call_extern_and_assert("halide_device_free", {buffer_var()});
    }

    Stmt do_copies(Stmt s, FindBufferUsage *precomputed = nullptr) {
        // Sniff what happens to the buffer inside the stmt
        FindBufferUsage local_finder(buffer, DeviceAPI::Host);
        if (!precomputed) {
            local_finder(s);
            precomputed = &local_finder;
        }
        FindBufferUsage &finder = *precomputed;

        // Track the last leaf that uses this buffer, so that the
        // caller can inject a device free after it.
        if (!finder.devices_touched.empty() ||
            !finder.devices_touched_by_extern.empty()) {
            last_use = s;
            // Block::make flattens nested Blocks, destroying pointer
            // identity. Walk to the last non-Block element so that
            // inject_free_after_last_use can find it after wrapping.
            while (const Block *b = last_use.as<Block>()) {
                last_use = b->rest;
            }
        }

        // Insert any appropriate copies/allocations before, and set
        // dirty flags after. Do not recurse into the stmt.

        // First figure out what happened
        bool touched_on_host = finder.devices_touched.count(DeviceAPI::Host);
        bool touched_on_device = finder.devices_touched.size() > (touched_on_host ? 1 : 0);
        bool written_on_host = finder.devices_writing.count(DeviceAPI::Host);
        bool written_on_device = finder.devices_writing.size() > (touched_on_host ? 1 : 0);

        DeviceAPI touching_device = DeviceAPI::None;
        for (DeviceAPI d : finder.devices_touched) {
            // TODO: looks dubious, but removing causes crashes in correctness_debug_to_file
            // with target=host-metal.
            if (d == DeviceAPI::Host) {
                continue;
            }
            internal_assert(touching_device == DeviceAPI::None)
                << "Buffer " << buffer << " was touched on multiple devices within a single leaf Stmt!\n";
            touching_device = d;
        }

        // Then figure out what to do
        bool needs_device_malloc = (touched_on_device &&
                                    (state.device_allocation_exists != True));

        bool needs_device_flip = (state.device_allocation_exists != False &&
                                  state.current_device != touching_device &&
                                  state.current_device != DeviceAPI::None &&
                                  touching_device != DeviceAPI::None &&
                                  !is_external);

        // TODO: If only written on device, and entirely clobbered on
        // device, a copy-to-device is not actually necessary.
        bool needs_copy_to_device = (touched_on_device &&
                                     ((state.host_dirty != False) ||
                                      needs_device_flip));

        if (needs_copy_to_device) {
            // halide_copy_to_device already does a halide_device_malloc if necessary.
            needs_device_malloc = false;
        }

        // Device flips go via host memory
        bool needs_copy_to_host = ((touched_on_host || needs_device_flip) &&
                                   (state.device_dirty != False));

        bool needs_host_dirty = (written_on_host &&
                                 (state.host_dirty != True));

        bool needs_device_dirty = (written_on_device &&
                                   (state.device_dirty != True));

        vector<Stmt> stmts;

        // Then do it, updating what we know about the buffer
        if (needs_copy_to_host) {
            stmts.push_back(make_copy_to_host());
            state.device_dirty = False;
        }

        // When flipping a buffer between devices, we need to free the
        // old device memory before allocating the new one.
        if (needs_device_flip) {
            stmts.push_back(make_host_dirty());
            stmts.push_back(make_device_free());
            state.device_allocation_exists = False;
            state.device_dirty = False;
        }

        if (needs_copy_to_device) {
            stmts.push_back(make_copy_to_device(touching_device));
            push_device_alignment_check(stmts);
            state.host_dirty = False;
            state.device_allocation_exists = True;
            state.current_device = touching_device;
        }

        if (needs_device_malloc) {
            stmts.push_back(make_device_malloc(touching_device));
            push_device_alignment_check(stmts);
            state.device_allocation_exists = True;
            state.current_device = touching_device;
        }

        stmts.push_back(s);

        if (needs_host_dirty) {
            stmts.push_back(make_host_dirty());
            state.host_dirty = True;
        }

        if (needs_device_dirty) {
            stmts.push_back(make_device_dirty());
            state.device_dirty = True;
        }

        s = Block::make(stmts);

        if (!finder.devices_touched_by_extern.empty()) {
            // This buffer was passed to an extern stage. Unless we
            // explicitly marked it after the stmt ran, we no longer
            // know the state of the dirty bits.
            if (!needs_host_dirty) {
                state.host_dirty = Unknown;
            }
            if (!needs_device_dirty) {
                state.device_dirty = Unknown;
            }
            // Also, the extern stage may have gifted a host
            // allocation, or flipped the buffer to another device.
            state.device_allocation_exists = Unknown;
            state.current_device = DeviceAPI::None;
        }

        return s;
    }

    // We want to break things down into a serial sequence of leaf
    // stmts, and possibly do copies and update state around each
    // leaf.
    Stmt visit(const For *op) override {
        FindBufferUsage finder(buffer, DeviceAPI::Host);
        finder(op);
        if (finder.devices_touched.size() > 1) {
            // The state of the buffer going into the loop is the
            // union of the state before the loop starts and the state
            // after one iteration. Just forget everything we know.
            Stmt saved_last_use = last_use;
            last_use = {};
            state = State{};
            Stmt s = IRMutator::visit(op);
            // Collapse inner last_use to the For itself, since a
            // device free must go after the entire loop.
            if (last_use.defined()) {
                last_use = s;
            } else {
                last_use = saved_last_use;
            }
            // The state after analyzing the loop body might not be the
            // true state if the loop ran for zero iterations. So
            // forget everything again.
            state = State{};
            return s;
        } else {
            return do_copies(op, &finder);
        }
    }

    Stmt visit(const Fork *op) override {
        return do_copies(op);
    }

    Stmt visit(const Evaluate *op) override {
        return do_copies(op);
    }

    Stmt visit(const LetStmt *op) override {
        // If op->value uses the buffer, we need to treat this as a
        // single leaf. Otherwise we can recurse.
        FindBufferUsage finder(buffer, DeviceAPI::Host);
        op->value.accept(&finder);
        if (finder.devices_touched.empty() &&
            finder.devices_touched_by_extern.empty()) {
            return IRMutator::visit(op);
        } else {
            return do_copies(op);
        }
    }

    Stmt visit(const AssertStmt *op) override {
        return do_copies(op);
    }

    Stmt visit(const Block *op) override {
        // If both sides of the block have no loops (and hence no
        // device transitions), treat it as a single leaf. This stops
        // host dirties from getting in between blocks of store stmts
        // that could be interleaved.
        bool has_loops = false;
        visit_with(op, [&](auto *self, const auto *s) {
            if constexpr (std::is_same_v<decltype(s), const For *>) {
                has_loops = true;
            } else if (!has_loops) {
                self->visit_base(s);
            }
        });
        if (has_loops) {
            return IRMutator::visit(op);
        } else {
            return do_copies(op);
        }
    }

    Stmt visit(const Store *op) override {
        return do_copies(op);
    }

    Stmt visit(const IfThenElse *op) override {
        Stmt saved_last_use = last_use;

        last_use = {};
        State old = state;
        Stmt then_case = mutate(op->then_case);
        bool then_touches = last_use.defined();
        State then_state = state;

        last_use = {};
        state = old;
        Stmt else_case = mutate(op->else_case);
        bool else_touches = last_use.defined();
        state.union_with(then_state);

        Stmt result = IfThenElse::make(op->condition, then_case, else_case);
        // Collapse inner last_use to the IfThenElse itself, since
        // a device free must go after the entire conditional.
        if (then_touches || else_touches) {
            last_use = result;
        } else {
            last_use = saved_last_use;
        }
        return result;
    }

public:
    // The last leaf stmt that uses the buffer. Used by the caller
    // to inject a device free after the last use.
    Stmt last_use;

    InjectBufferCopiesForSingleBuffer(const std::string &b, bool e, MemoryType m, int device_alignment = 0)
        : buffer(b), is_external(e), memory_type(m), device_alignment(device_alignment) {
        if (is_external) {
            // The state of the buffer is totally unknown, which is
            // the default constructor for this->state
        } else {
            // This is a fresh allocation
            state.device_allocation_exists = False;
            state.device_dirty = False;
            state.host_dirty = False;
            state.current_device = DeviceAPI::None;
        }
    }
};

// Inject the buffer-handling logic for all internal
// allocations. Inputs and outputs are handled below.
class InjectBufferCopies : public IRMutator {
protected:
    using IRMutator::visit;

    // Whether the pipeline is being profiled, so we know whether to emit
    // allocation markers for device-only buffers whose host allocation we
    // strip below (the profiler tracks memory at the host Allocate, which
    // no longer carries a size for these).
    bool profiling;

    // Inject the registration of a device destructor just after the
    // .buffer symbol is defined (which is safely before the first
    // device_malloc).
    class InjectDeviceDestructor : public IRMutator {
    protected:
        using IRMutator::visit;

        Stmt visit(const LetStmt *op) override {
            if (op->name == buffer) {
                Expr buf = Variable::make(type_of<struct halide_buffer_t *>(), buffer);
                Stmt destructor =
                    Evaluate::make(Call::make(Handle(), Call::register_destructor,
                                              {Expr("halide_device_free_as_destructor"), buf}, Call::Intrinsic));
                Stmt body = Block::make(destructor, op->body);
                return op->with(op->value, body);
            } else {
                return IRMutator::visit(op);
            }
        }

        string buffer;

    public:
        InjectDeviceDestructor(string b)
            : buffer(std::move(b)) {
        }
    };

    // Find the let stmt that defines the .buffer and insert inside of
    // it a combined host/dev allocation, a destructor registration,
    // and an Allocate node that takes its host field from the
    // .buffer.
    class InjectCombinedAllocation : public IRMutator {
    protected:
        using IRMutator::visit;

        Stmt visit(const LetStmt *op) override {
            if (op->name == buffer + ".buffer") {
                Expr buf = Variable::make(type_of<struct halide_buffer_t *>(), buffer + ".buffer");
                Stmt body = op->body;

                // The allocate node is innermost
                Expr host = Call::make(Handle(), Call::buffer_get_host, {buf}, Call::Extern);
                body = Allocate::make(buffer, type, MemoryType::Heap, extents, condition, body,
                                      host, "halide_device_host_nop_free");

                // Then the destructor
                Stmt destructor =
                    Evaluate::make(Call::make(Handle(), Call::register_destructor,
                                              {Expr("halide_device_and_host_free_as_destructor"), buf},
                                              Call::Intrinsic));
                body = Block::make(destructor, body);

                // Then the device_and_host malloc
                Stmt device_malloc = call_extern_and_assert("halide_device_and_host_malloc",
                                                            {buf, device_interface});
                if (!is_const_one(condition)) {
                    device_malloc = IfThenElse::make(condition, device_malloc);
                }
                body = Block::make(device_malloc, body);

                // In the value, we want to use null for the initial value of the host field.
                Expr value = substitute(buffer, reinterpret(Handle(), make_zero(UInt(64))), op->value);

                // Rewrap the letstmt
                return op->with(value, body);
            } else {
                return IRMutator::visit(op);
            }
        }

        string buffer;
        Type type;
        vector<Expr> extents;
        Expr condition;
        Expr device_interface;

    public:
        InjectCombinedAllocation(string b, Type t, vector<Expr> e, Expr c, Expr d)
            : buffer(std::move(b)), type(t), extents(std::move(e)),
              condition(std::move(c)), device_interface(std::move(d)) {
        }
    };

    Stmt inject_free_after_last_use(Stmt body, const Stmt &last_use, const Stmt &free_stmt) {
        bool success = false;
        body = mutate_with(
            body,
            [&](auto *self, const Stmt &op) {
                if (op.same_as(last_use)) {
                    internal_assert(!success);
                    success = true;
                    return Block::make(last_use, free_stmt);
                }
                return self->mutate_base(op);
            });
        internal_assert(success);
        return body;
    }

    Stmt visit(const Allocate *op) override {
        FindBufferUsage finder(op->name, DeviceAPI::Host);
        finder(op->body);

        bool touched_on_host = finder.devices_touched.count(DeviceAPI::Host);
        bool touched_on_device = finder.devices_touched.size() > (touched_on_host ? 1 : 0);

        if (!touched_on_device && finder.devices_touched_by_extern.empty()) {
            // Boring.
            return IRMutator::visit(op);
        }

        Stmt body = mutate(op->body);

        InjectBufferCopiesForSingleBuffer injector(op->name, false, op->memory_type);
        body = injector(body);

        string buffer_name = op->name + ".buffer";
        Expr buffer = Variable::make(Handle(), buffer_name);

        // Device what type of allocation to make.

        if (touched_on_host && finder.devices_touched.size() == 2) {
            // Touched on a single device and the host. Use a combined allocation.
            DeviceAPI touching_device = DeviceAPI::None;
            for (DeviceAPI d : finder.devices_touched) {
                if (d != DeviceAPI::Host) {
                    touching_device = d;
                }
            }

            // Make a device_and_host_free stmt

            if (injector.last_use.defined()) {
                Stmt device_free = call_extern_and_assert("halide_device_and_host_free", {buffer});
                body = inject_free_after_last_use(body, injector.last_use, device_free);
            }

            Expr device_interface = make_device_interface_call(touching_device, op->memory_type);

            return InjectCombinedAllocation(op->name, op->type, op->extents,
                                            op->condition, device_interface)(body);
        } else {
            // Only touched on host but passed to an extern stage, or
            // only touched on device, or touched on multiple
            // devices. Do separate device and host allocations.

            // Inject device_free after the last use. Must happen
            // before InjectDeviceDestructor, which modifies the tree.
            if (injector.last_use.defined()) {
                Stmt device_free = call_extern_and_assert("halide_device_free", {buffer});
                body = inject_free_after_last_use(body, injector.last_use, device_free);
            }

            // Add a device destructor
            body = InjectDeviceDestructor(buffer_name)(body);

            Expr condition = op->condition;
            bool touched_on_one_device = !touched_on_host && finder.devices_touched.size() == 1 &&
                                         (finder.devices_touched_by_extern.empty() ||
                                          (finder.devices_touched_by_extern.size() == 1 &&
                                           *(finder.devices_touched.begin()) == *(finder.devices_touched_by_extern.begin())));
            if (touched_on_one_device) {
                condition = const_false();
                // There's no host allocation, so substitute any
                // references to it (e.g. the one in the make_buffer
                // call) with NULL.
                body = substitute(op->name, reinterpret(Handle(), make_zero(UInt(64))), body);
                if (profiling) {
                    // The storage still exists on the device, but with no
                    // host Allocate size the profiler can't see it. Emit a
                    // declare_allocation marker carrying the device
                    // allocation's byte size so it gets billed to this Func.
                    // A 0-dimensional allocation (empty extents) holds one
                    // element, so start the product at the element size.
                    Expr size_bytes = make_const(UInt(64), op->type.bytes());
                    for (const Expr &extent : op->extents) {
                        size_bytes *= cast<uint64_t>(extent);
                    }
                    size_bytes = simplify(size_bytes);
                    Expr marker = Call::make(Int(32), Call::declare_allocation,
                                             {Expr(op->name),
                                              size_bytes,
                                              make_const(Int(32), (int)op->memory_type)},
                                             Call::Intrinsic);
                    body = Block::make(Evaluate::make(marker), body);
                }
            }

            return op->with(op->extents, condition, body);
        }
    }

    Stmt visit(const For *op) override {
        if (op->device_api != DeviceAPI::Host &&
            op->device_api != DeviceAPI::SMEStreaming &&
            op->device_api != DeviceAPI::None) {
            // Don't enter device loops
            return op;
        } else {
            return IRMutator::visit(op);
        }
    }

public:
    InjectBufferCopies(bool profiling)
        : profiling(profiling) {
    }
};

// Find the site in the IR where we want to inject the copies/dirty
// flags for the inputs and outputs. It's the innermost IR node that
// contains all ProducerConsumer nodes. Often this is the outermost
// ProducerConsumer node. Sometimes it's a Block containing a pair of
// them.
class FindOutermostProduce : public IRVisitor {
protected:
    using IRVisitor::visit;

    void visit(const Block *op) override {
        op->first.accept(this);
        if (result.defined()) {
            result = op;
        } else {
            op->rest.accept(this);
        }
    }

    void visit(const ProducerConsumer *op) override {
        result = op;
    }

public:
    Stmt result;
};

// Inject the buffer handling code for the inputs and outputs at the
// appropriate site.
class InjectBufferCopiesForInputsAndOutputs : public IRMutator {
protected:
    Stmt site;

    // Find all references to external buffers.
    class FindInputsAndOutputs : public IRVisitor {
    protected:
        using IRVisitor::visit;

        void include(const Parameter &p) {
            if (p.defined()) {
                result.insert(p.name());
                result_storage[p.name()] = p.memory_type();
                const int default_align = p.type().is_struct() ? p.type().struct_type()->alignment() : p.type().bytes();
                if (p.is_buffer() && p.device_alignment() != default_align) {
                    result_device_alignment[p.name()] = p.device_alignment();
                }
            }
        }

        void include(const Buffer<> &b) {
            if (b.defined()) {
                result.insert(b.name());
                result_storage[b.name()] = MemoryType::Auto;
            }
        }

        void visit(const Variable *op) override {
            include(op->param);
            include(op->image);
        }

        void visit(const Load *op) override {
            include(op->param);
            include(op->image);
            IRVisitor::visit(op);
        }

        void visit(const Store *op) override {
            include(op->param);
            IRVisitor::visit(op);
        }

        void visit(const Call *op) override {
            // We shouldn't need to look for Buffers here,
            // since we expect this to be run after StorageFlattening.
            // Add an assertion check just in case a change to lowering ever
            // subverts this ordering expectation.
            internal_assert(op->call_type != Call::Halide &&
                            op->call_type != Call::Image);
            IRVisitor::visit(op);
        }

    public:
        set<string> result;
        std::map<string, MemoryType> result_storage;
        std::map<string, int> result_device_alignment;
    };

public:
    using IRMutator::mutate;

    Stmt mutate(const Stmt &s) override {
        if (s.same_as(site)) {
            FindInputsAndOutputs finder;
            finder(s);
            Stmt new_stmt = s;
            for (const string &buf : finder.result) {
                auto it = finder.result_device_alignment.find(buf);
                int device_alignment = it == finder.result_device_alignment.end() ? 0 : it->second;
                new_stmt = InjectBufferCopiesForSingleBuffer(buf, true, finder.result_storage.at(buf), device_alignment)(new_stmt);
            }
            return new_stmt;
        } else {
            return IRMutator::mutate(s);
        }
    }

    InjectBufferCopiesForInputsAndOutputs(Stmt s)
        : site(std::move(s)) {
    }
};

}  // namespace

Stmt inject_host_dev_buffer_copies(Stmt s, const Target &t) {
    // Hexagon code assumes that the host-based wrapper code
    // handles all copies to/from device, so this isn't necessary;
    // furthermore, we would actually generate wrong code by proceeding
    // here, as this implementation assumes we start from the host (which
    // isn't true for Hexagon), and that it's safe to inject calls to copy
    // and/or mark things dirty (which also isn't true for Hexagon).
    if (t.arch == Target::Hexagon) {
        return s;
    }

    // Handle internal allocations
    bool profiling = t.has_feature(Target::Profile) || t.has_feature(Target::ProfileByTimer);
    s = InjectBufferCopies(profiling)(s);

    // Handle inputs and outputs
    FindOutermostProduce outermost;
    outermost(s);
    if (outermost.result.defined()) {
        // If the entire pipeline simplified away, or just dispatches
        // to another pipeline, there may be no outermost produce.
        s = InjectBufferCopiesForInputsAndOutputs(outermost.result)(s);
    }

    return s;
}

}  // namespace Internal
}  // namespace Halide
