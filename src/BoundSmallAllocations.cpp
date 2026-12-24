#include "BoundSmallAllocations.h"
#include "BoundsTracker.h"
#include "CodeGen_Internal.h"
#include "IRMutator.h"
#include "IROperator.h"

namespace Halide {
namespace Internal {

namespace {

// Find a constant upper bound on the size of each thread-local allocation
class BoundSmallAllocations : public IRMutator {
    using IRMutator::visit;

    // Track constant bounds
    BoundsTracker tracker;

    template<typename LetOrLetStmt>
    auto visit_let(const LetOrLetStmt *op) -> decltype(op->body) {
        // Visit an entire chain of lets in a single method to conserve stack space.
        struct Frame {
            const LetOrLetStmt *op;
            BoundsTracker::Binding binding;
            Frame(const LetOrLetStmt *op, BoundsTracker &tracker)
                : op(op),
                  binding(tracker.push_let(op->name, op->value)) {
            }
        };
        std::vector<Frame> frames;
        decltype(op->body) result;

        do {
            result = op->body;
            frames.emplace_back(op, tracker);
        } while ((op = result.template as<LetOrLetStmt>()));

        result = mutate(result);

        for (const auto &frame : reverse_view(frames)) {
            result = frame.op->with(frame.op->value, result);
        }

        return result;
    }

    Stmt visit(const LetStmt *op) override {
        return visit_let(op);
    }

    Expr visit(const Let *op) override {
        return visit_let(op);
    }

    bool in_thread_loop = false;

    DeviceAPI device_api = DeviceAPI::None;

    Stmt visit(const For *op) override {
        auto binding = tracker.push_for(op->name, op->min, op->max);
        bool new_in_thread_loop =
            in_thread_loop || op->for_type == ForType::GPUThread;
        ScopedValue<bool> old_in_thread_loop(in_thread_loop, new_in_thread_loop);
        DeviceAPI new_device_api =
            op->device_api == DeviceAPI::None ? device_api : op->device_api;
        ScopedValue<DeviceAPI> old_device_api(device_api, new_device_api);
        return IRMutator::visit(op);
    }

    bool must_be_constant(MemoryType memory_type) const {
        return memory_type == MemoryType::Register || memory_type == MemoryType::Scalar;
    }

    void check_scalar_on_host(const std::string &name, MemoryType memory_type) const {
        user_assert(memory_type != MemoryType::Scalar ||
                    (!in_thread_loop && (device_api == DeviceAPI::None || device_api == DeviceAPI::Host)))
            << "Allocation " << name << " is stored in MemoryType::Scalar inside a loop on a GPU. "
            << "MemoryType::Scalar is only supported on CPU targets; use MemoryType::Register instead.\n";
    }

    Stmt visit(const Realize *op) override {
        // Called pre-storage-flattening. At this point we just want
        // to ensure any extents on allocations which *must* be
        // constant *are* constant.
        check_scalar_on_host(op->name, op->memory_type);
        if (must_be_constant(op->memory_type)) {
            Region region = op->bounds;
            bool changed = false;
            bool found_non_constant_extent = false;
            for (Range &r : region) {
                std::optional<int64_t> bound = tracker.find_constant_bound(r.extent, Direction::Upper);
                // We can allow non-constant extents for now, as long as all
                // remaining dimensions are 1 (so the stride is unused, which
                // will be non-constant).
                user_assert(!found_non_constant_extent || (bound && *bound == 1))
                    << "Was unable to infer constant upper bound on extent of realization "
                    << op->name << ". Use Func::bound_extent to specify it manually.";
                found_non_constant_extent = found_non_constant_extent || !bound;
                if (bound && !is_const(r.extent, *bound)) {
                    r.extent = make_const(r.extent.type(), *bound);
                    changed = true;
                }
            }

            Stmt body = mutate(op->body);
            if (changed || !body.same_as(op->body)) {
                return op->with(region, op->condition, body);
            } else {
                return op;
            }
        } else {
            return IRMutator::visit(op);
        }
    }

    Stmt visit(const Allocate *op) override {
        check_scalar_on_host(op->name, op->memory_type);
        Expr total_extent = make_const(Int(64), 1);
        for (const Expr &e : op->extents) {
            total_extent *= e;
        }
        std::optional<int64_t> const_size = tracker.find_constant_bound(total_extent, Direction::Upper);

        if (!const_size && must_be_constant(op->memory_type)) {
            user_assert(op->memory_type != MemoryType::Register && op->memory_type != MemoryType::Scalar)
                << "Allocation " << op->name << " has a dynamic size. "
                << "Only fixed-size allocations can be stored in registers. "
                << "Try storing on the heap or stack instead.";
        }

        int64_t size = const_size ? *const_size : 0;

        if (const_size && size <= 0 && !op->new_expr.defined()) {
            // This allocation is dead. A negative size means some extent is
            // negative, so the region is empty.
            return op->with({0}, const_false(), mutate(op->body));
        }

        // 128 bytes is a typical minimum allocation size in
        // halide_malloc. For now we are very conservative, and only
        // round sizes up to a constant if they're smaller than that.
        int malloc_overhead = 128 / op->type.bytes();
        if (const_size &&
            (in_thread_loop ||
             (op->memory_type == MemoryType::Stack && can_allocation_fit_on_stack(size)) ||
             must_be_constant(op->memory_type) ||
             (op->memory_type == MemoryType::Auto && size <= malloc_overhead))) {
            user_assert(size >= 0 && size < (int64_t)1 << 31)
                << "Allocation " << op->name << " has a size greater than 2^31: " << size << "\n";
            return op->with({(int32_t)size}, op->condition, mutate(op->body));
        } else {
            return IRMutator::visit(op);
        }
    }
};

}  // namespace

Stmt bound_small_allocations(const Stmt &s) {
    return BoundSmallAllocations()(s);
}

}  // namespace Internal
}  // namespace Halide
