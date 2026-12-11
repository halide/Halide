#include "Memoization.h"
#include "Error.h"
#include "ExternFuncArgument.h"
#include "Function.h"
#include "IRMutator.h"
#include "IROperator.h"
#include "IRVisitor.h"
#include "Util.h"

#include <map>

namespace Halide {
namespace Internal {

namespace {

// Finds the values that go in the cache key of a memoized Func.
class FindParameterDependencies : public IRGraphVisitor {
    std::set<Function, Function::Compare> visited_functions;

    using IRGraphVisitor::visit;

    void visit(const Call *call) override {
        if (call->param.defined()) {
            record(call->param);
        }

        if (call->is_intrinsic(Call::memoize_expr)) {
            // memoize_expr(x) is keyed on x. memoize_expr(x, tags...) is
            // keyed on the tags, and nothing inside x is visited.
            internal_assert(!call->args.empty());
            size_t first_key = call->args.size() == 1 ? 0 : 1;
            for (size_t i = first_key; i < call->args.size(); i++) {
                record(call->args[i]);
            }
        } else {
            if (call->func.defined()) {
                visit_function(Function(call->func));
            }
            IRGraphVisitor::visit(call);
        }
    }

    void visit(const Load *load) override {
        if (load->param.defined()) {
            record(load->param);
        }
        IRGraphVisitor::visit(load);
    }

    void visit(const Variable *var) override {
        if (var->param.defined()) {
            if (var->param.is_buffer() && !var->type.is_handle()) {
                record(memoize_tag(var));
            } else {
                record(var->param);
            }
        }
        IRGraphVisitor::visit(var);
    }

    void record(const Parameter &parameter) {
        internal_assert(!parameter.is_buffer())
            << "Buffer parameter " << parameter.name()
            << " encountered in computed_cached computation.\n"
            << "Computations which depend on buffer parameters "
            << "cannot be scheduled compute_cached.\n"
            << "Use memoize_tag to provide cache key information for buffer.\n";
        internal_assert(!parameter.type().is_handle())
            << "Handle parameter " << parameter.name()
            << " encountered in computed_cached computation.\n"
            << "Computations which depend on handle parameters "
            << "cannot be scheduled compute_cached.\n"
            << "Use memoize_tag to provide cache key information for handle.\n";
        record(parameter.name(), Variable::make(parameter.type(), parameter.name(), parameter));
    }

    void record(const Expr &expr) {
        record(unique_name("memoize_tag"), expr);
    }

    void record(const std::string &name, const Expr &value) {
        dependencies[{value.type().bytes(), name}] = value;
    }

public:
    void visit_function(const Function &function) {
        if (const auto [_, inserted] = visited_functions.insert(function); !inserted) {
            return;
        }
        function.accept(this);

        if (function.has_extern_definition()) {
            for (const auto &extern_arg : function.extern_arguments()) {
                if (extern_arg.is_buffer()) {
                    record(Parameter(extern_arg.buffer.type(), true,
                                     extern_arg.buffer.dimensions(),
                                     extern_arg.buffer.name()));
                } else if (extern_arg.is_image_param()) {
                    record(extern_arg.image_param);
                }
            }
        }
    }

    // The values in the cache key, ordered by (size in bytes, name).
    std::map<std::pair<int, std::string>, Expr> dependencies;
};

// TODO: Using the full names in the key results in a (hopefully incredibly
// slight) performance difference based on how one names filters and
// functions. It is arguably a little easier to debug if something
// goes wrong as one doesn't need to destructure the cache key by hand
// in the debugger. Also, if a pointer is used, a counter must also be
// put in the cache key to avoid aliasing on reuse of the address in
// JIT situations where code is regenerated into the same region of
// memory.
//
// There is a plan to change the hash function used in the cache and
// after that happens, we'll measure performance again and maybe decide
// to choose one path or the other (see Git history for the implementation.
// It was deleted as part of the address_of intrinsic cleanup).

// The layout of the cache key of a memoized Func: a pointer to a string
// identifying the pipeline and Func, then the memoize instance, then
// padding up to the alignment of the dependencies, then the dependencies.
class KeyInfo {
    FindParameterDependencies dependencies;
    const Function &function;
    const std::string &top_level_name;
    int memoize_instance;
    int header_size;

    std::string key_name() const {
        return function.name() + ".cache_key";
    }

    std::vector<Expr> cache_call_args() const {
        std::vector<Expr> buffers;
        if (function.outputs() == 1) {
            buffers.push_back(Variable::make(type_of<halide_buffer_t *>(), function.name() + ".buffer"));
        } else {
            for (int i = 0; i < function.outputs(); i++) {
                buffers.push_back(Variable::make(type_of<halide_buffer_t *>(), function.name() + "." + std::to_string(i) + ".buffer"));
            }
        }
        return {Variable::make(type_of<uint8_t *>(), key_name()),
                key_size,
                Variable::make(type_of<halide_buffer_t *>(), function.name() + ".computed_bounds.buffer"),
                function.outputs(),
                Call::make(type_of<halide_buffer_t **>(), Call::make_struct, buffers, Call::Intrinsic)};
    }

public:
    int key_size;

    KeyInfo(const Function &function, const std::string &top_level_name, int memoize_instance)
        : function(function), top_level_name(top_level_name), memoize_instance(memoize_instance) {
        dependencies.visit_function(function);
        int max_size = 1;
        for (const auto &[key, value] : dependencies.dependencies) {
            max_size = std::max(max_size, key.first);
        }
        int alignment = std::min<int>(next_power_of_two(max_size), 16);
        header_size = align_up(Handle().bytes() + 4, alignment);
        key_size = header_size;
        for (const auto &[key, value] : dependencies.dependencies) {
            key_size += key.first;
        }
    }

    // Fills in the uint8 allocation of size key_size named by key_name().
    // Values are stored largest first, so each is aligned to its size.
    Stmt generate_key() const {
        const std::string &function_name = function.origin_name();
        std::vector<Stmt> writes;
        writes.push_back(Store::make(key_name(),
                                     StringImm::make(std::to_string(top_level_name.size()) + ":" + top_level_name +
                                                     std::to_string(function_name.size()) + ":" + function_name),
                                     0));
        int index = Handle().bytes();
        writes.push_back(Store::make(key_name(), memoize_instance, index / 4));
        index += 4;
        for (; index < header_size; index++) {
            writes.push_back(Store::make(key_name(), make_zero(UInt(8)), index));
        }
        for (const auto &[key, value] : reverse_view(dependencies.dependencies)) {
            int size = key.first;
            writes.push_back(Store::make(key_name(), value, index / size));
            index += size;
        }
        return Block::make(writes);
    }

    // Returns 1 on a cache miss, in which case the realization must be
    // computed, 0 if the realization was found in the cache, and -1 if
    // out of memory.
    Expr generate_lookup() const {
        return Call::make(Int(32), "halide_memoization_cache_lookup", cache_call_args(), Call::Extern);
    }

    Stmt store_computation(const Expr &eviction_key) const {
        std::vector<Expr> args = cache_call_args();
        args.push_back(make_bool(eviction_key.defined()));
        args.push_back(eviction_key.defined() ? eviction_key : make_zero(UInt(64)));
        return Evaluate::make(Call::make(Int(32), "halide_memoization_cache_store", args, Call::Extern));
    }
};

// Inject caching structure around memoized realizations.
class InjectMemoization : public IRMutator {
public:
    const std::map<std::string, Function> &env;
    int memoize_instance;
    const std::string &top_level_name;
    const std::vector<Function> &outputs;

    InjectMemoization(const std::map<std::string, Function> &e,
                      int memoize_instance,
                      const std::string &name,
                      const std::vector<Function> &outputs)
        : env(e), memoize_instance(memoize_instance), top_level_name(name), outputs(outputs) {
    }

private:
    using IRMutator::visit;

    const Function *find_memoized(const std::string &name) const {
        auto iter = env.find(name);
        if (iter != env.end() && iter->second.schedule().memoized()) {
            return &iter->second;
        }
        return nullptr;
    }

    Stmt visit(const Realize *op) override {
        const Function *f = find_memoized(op->name);
        if (!f) {
            return IRMutator::visit(op);
        }

        for (const Function &o : outputs) {
            user_assert(!f->same_as(o))
                << "Function " << f->name() << " cannot be memoized because "
                << "it an output of pipeline " << top_level_name << ".\n";
        }

        // There are currently problems with the cache key
        // construction getting moved above the scope of use if
        // the the compute and store levels are different. It also
        // has implications for the cache compute/allocated bounds
        // logic. And it isn't clear it is useful for
        // anything. Hence this is currently an error.
        user_assert(f->schedule().compute_level().match(f->schedule().store_level()))
            << "Function " << f->name() << " cannot be memoized because "
            << "it has compute and storage scheduled at different loop levels.\n";

        Stmt body = mutate(op->body);

        KeyInfo key_info(*f, top_level_name, memoize_instance);

        std::string cache_result_name = op->name + ".cache_result";
        Expr cache_result = Variable::make(Int(32), cache_result_name);

        const Expr &eviction_key = f->schedule().memoize_eviction_key();
        if (eviction_key.defined()) {
            internal_assert(eviction_key.type() == UInt(64)) << "Logic error: bad type for memoization eviction key in expr: " << eviction_key << " .\n";
            body = LetStmt::make(op->name + ".cache_eviction_key", eviction_key, body);
        }

        body = LetStmt::make(op->name + ".cache_miss", Cast::make(Bool(), cache_result), body);
        body = Block::make(AssertStmt::make(cache_result != -1,
                                            Call::make(Int(32), "halide_error_out_of_memory", {}, Call::Extern)),
                           body);
        body = LetStmt::make(cache_result_name, key_info.generate_lookup(), body);

        BufferBuilder builder;
        builder.dimensions = f->dimensions();
        std::string max_stage_num = std::to_string(f->updates().size());
        for (const std::string &arg : f->args()) {
            std::string prefix = concat_strings(op->name, ".s", max_stage_num, ".", arg);
            Expr min = Variable::make(Int(32), prefix + ".min");
            Expr max = Variable::make(Int(32), prefix + ".max");
            builder.mins.push_back(min);
            builder.extents.push_back(max + 1 - min);
        }
        body = LetStmt::make(op->name + ".computed_bounds.buffer", builder.build(), body);

        body = Block::make(key_info.generate_key(), body);
        body = Allocate::make(op->name + ".cache_key", UInt(8), MemoryType::Stack, {key_info.key_size},
                              const_true(), body);

        return op->with(op->bounds, op->condition, body);
    }

    Stmt visit(const ProducerConsumer *op) override {
        const Function *f = find_memoized(op->name);
        if (!f || !op->is_producer) {
            return IRMutator::visit(op);
        }

        // The error checking was done when visiting the Realize node.
        Expr cache_miss = Variable::make(Bool(), op->name + ".cache_miss");
        Expr eviction_key;
        if (f->schedule().memoize_eviction_key().defined()) {
            eviction_key = Variable::make(UInt(64), op->name + ".cache_eviction_key");
        }
        KeyInfo key_info(*f, top_level_name, memoize_instance);
        Stmt body = Block::make(mutate(op->body),
                                IfThenElse::make(cache_miss, key_info.store_computation(eviction_key)));
        return op->with(IfThenElse::make(cache_miss, body));
    }
};

}  // namespace

Stmt inject_memoization(const Stmt &s, const std::map<std::string, Function> &env,
                        const std::string &name,
                        const std::vector<Function> &outputs) {
    // Cache keys use the addresses of names of Funcs. For JIT, a
    // counter for the pipeline is needed as the address may be reused
    // across pipelines. This isn't a problem when using full names as
    // the function names already are uniquefied by a counter.
    static std::atomic<int> memoize_instance{0};

    InjectMemoization injector(env, memoize_instance++, name, outputs);

    return injector(s);
}

namespace {

class RewriteMemoizedAllocations : public IRMutator {
public:
    RewriteMemoizedAllocations(const std::map<std::string, Function> &e)
        : env(e) {
    }

private:
    const std::map<std::string, Function> &env;
    std::map<std::string, std::vector<const Allocate *>> pending_memoized_allocations;
    std::string innermost_realization_name;

    // Strips any tuple index suffix (".<digits>") from an allocation name.
    std::string get_realization_name(const std::string &allocation_name) {
        size_t dot = allocation_name.rfind('.');
        if (dot != std::string::npos &&
            std::all_of(allocation_name.begin() + dot + 1, allocation_name.end(), ::isdigit)) {
            return allocation_name.substr(0, dot);
        }
        return allocation_name;
    }

    using IRMutator::visit;

    Stmt visit(const Allocate *allocation) override {
        std::string realization_name = get_realization_name(allocation->name);
        auto iter = env.find(realization_name);

        if (iter != env.end() && iter->second.schedule().memoized()) {
            ScopedValue<std::string> old_innermost_realization_name(innermost_realization_name, realization_name);
            pending_memoized_allocations[innermost_realization_name].push_back(allocation);
            return mutate(allocation->body);
        } else {
            return IRMutator::visit(allocation);
        }
    }

    Expr visit(const Call *call) override {
        if (!innermost_realization_name.empty() &&
            call->name == Call::buffer_init) {
            internal_assert(call->args.size() >= 3)
                << "RewriteMemoizedAllocations: _halide_buffer_init call with fewer than two args.\n";

            // Rewrite _halide_buffer_init to use a nullptr handle for the host pointer.
            const Variable *var = call->args[2].as<Variable>();
            if (var && get_realization_name(var->name) == innermost_realization_name) {
                std::vector<Expr> args = call->args;
                args[2] = make_zero(Handle());
                return call->with(args);
            }
        }

        return IRMutator::visit(call);
    }

    Stmt visit(const LetStmt *let) override {
        if (let->name == innermost_realization_name + ".cache_miss") {
            Expr value = mutate(let->value);
            Stmt body = mutate(let->body);

            for (const auto *allocation : reverse_view(pending_memoized_allocations[innermost_realization_name])) {
                body = Allocate::make(allocation->name, allocation->type, allocation->memory_type, allocation->extents, allocation->condition, body,
                                      Call::make(Handle(), Call::buffer_get_host,
                                                 {Variable::make(type_of<struct halide_buffer_t *>(), allocation->name + ".buffer")}, Call::Extern),
                                      "halide_memoization_cache_release");
            }

            pending_memoized_allocations.erase(innermost_realization_name);

            return let->with(value, body);
        } else {
            return IRMutator::visit(let);
        }
    }
};

}  // namespace

Stmt rewrite_memoized_allocations(const Stmt &s, const std::map<std::string, Function> &env) {
    return RewriteMemoizedAllocations(env)(s);
}

}  // namespace Internal
}  // namespace Halide
