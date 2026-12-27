#include "fuzz_stats.h"

#include "Halide.h"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

namespace Halide {

namespace {

struct ValueSummary {
    uint64_t count = 0;
    int64_t min_val = 0;
    int64_t max_val = 0;
    // Bounded reservoir of samples for percentile estimates.
    static constexpr size_t kMaxSamples = 4096;
    std::vector<int64_t> samples;

    void observe(int64_t v) {
        if (count == 0) {
            min_val = max_val = v;
        } else {
            min_val = std::min(min_val, v);
            max_val = std::max(max_val, v);
        }
        if (samples.size() < kMaxSamples) {
            samples.push_back(v);
        } else {
            // Deterministic stride replacement keeps percentiles representative
            // without requiring RNG state.
            samples[count % kMaxSamples] = v;
        }
        count++;
    }

    int64_t percentile(double p) const {
        if (samples.empty()) {
            return 0;
        }
        std::vector<int64_t> sorted = samples;
        std::sort(sorted.begin(), sorted.end());
        size_t idx = static_cast<size_t>(p * static_cast<double>(sorted.size() - 1));
        return sorted[std::min(idx, sorted.size() - 1)];
    }
};

struct StatsData {
    mutable std::mutex mtx;
    uint64_t iterations = 0;
    uint64_t total_elapsed_ns = 0;
    uint64_t exhausted_count = 0;
    ValueSummary iter_ns;
    ValueSummary fdp_bytes;
    std::map<std::string, uint64_t> counters;
    std::map<std::string, ValueSummary> values;
};

StatsData &stats_data() {
    static StatsData data;
    return data;
}

const char *node_type_name(Internal::IRNodeType t) {
    using NT = Internal::IRNodeType;
    switch (t) {
    case NT::IntImm:
        return "IntImm";
    case NT::UIntImm:
        return "UIntImm";
    case NT::FloatImm:
        return "FloatImm";
    case NT::StringImm:
        return "StringImm";
    case NT::Broadcast:
        return "Broadcast";
    case NT::Cast:
        return "Cast";
    case NT::Reinterpret:
        return "Reinterpret";
    case NT::Add:
        return "Add";
    case NT::Sub:
        return "Sub";
    case NT::Mul:
        return "Mul";
    case NT::Div:
        return "Div";
    case NT::Mod:
        return "Mod";
    case NT::Min:
        return "Min";
    case NT::Max:
        return "Max";
    case NT::EQ:
        return "EQ";
    case NT::NE:
        return "NE";
    case NT::LT:
        return "LT";
    case NT::LE:
        return "LE";
    case NT::GT:
        return "GT";
    case NT::GE:
        return "GE";
    case NT::And:
        return "And";
    case NT::Or:
        return "Or";
    case NT::Not:
        return "Not";
    case NT::Select:
        return "Select";
    case NT::Load:
        return "Load";
    case NT::Ramp:
        return "Ramp";
    case NT::Call:
        return "Call";
    case NT::Let:
        return "Let";
    case NT::Shuffle:
        return "Shuffle";
    case NT::VectorReduce:
        return "VectorReduce";
    case NT::Variable:
        return "Variable";
    default:
        return "Other";
    }
}

std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out;
}

class ExprStatsVisitor : public Internal::IRVisitor {
public:
    int64_t tree_visits = 0;
    int64_t unique_nodes = 0;
    int64_t cur_depth = 0;
    int64_t max_depth = 0;
    std::map<std::string, uint64_t> node_counts;
    std::map<std::string, uint64_t> type_counts;
    std::map<std::string, uint64_t> lane_counts;
    std::set<const Internal::IRNode *> seen;

    void visit_expr(const Expr &e) {
        if (!e.defined()) {
            return;
        }
        tree_visits++;
        cur_depth++;
        max_depth = std::max(max_depth, cur_depth);
        if (seen.insert(e.get()).second) {
            unique_nodes++;
            node_counts[std::string("ir.node.") + node_type_name(e.node_type())]++;
            std::ostringstream ts;
            ts << "ir.type." << e.type().element_of();
            type_counts[ts.str()]++;
            lane_counts["ir.lanes." + std::to_string(e.type().lanes())]++;
            if (const auto *call = e.as<Internal::Call>()) {
                if (call->is_intrinsic()) {
                    node_counts["ir.intrinsic." + call->name]++;
                }
            }
            e.accept(this);
        }
        cur_depth--;
    }

protected:
    using Internal::IRVisitor::visit;

    void visit(const Internal::Cast *op) override {
        visit_expr(op->value);
    }
    void visit(const Internal::Reinterpret *op) override {
        visit_expr(op->value);
    }
    void visit(const Internal::Add *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::Sub *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::Mul *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::Div *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::Mod *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::Min *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::Max *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::EQ *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::NE *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::LT *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::LE *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::GT *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::GE *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::And *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::Or *op) override {
        visit_expr(op->a);
        visit_expr(op->b);
    }
    void visit(const Internal::Not *op) override {
        visit_expr(op->a);
    }
    void visit(const Internal::Select *op) override {
        visit_expr(op->condition);
        visit_expr(op->true_value);
        visit_expr(op->false_value);
    }
    void visit(const Internal::Load *op) override {
        visit_expr(op->predicate);
        visit_expr(op->index);
    }
    void visit(const Internal::Ramp *op) override {
        visit_expr(op->base);
        visit_expr(op->stride);
    }
    void visit(const Internal::Broadcast *op) override {
        visit_expr(op->value);
    }
    void visit(const Internal::Call *op) override {
        for (const Expr &arg : op->args) {
            visit_expr(arg);
        }
    }
    void visit(const Internal::Let *op) override {
        visit_expr(op->value);
        visit_expr(op->body);
    }
    void visit(const Internal::Shuffle *op) override {
        for (const Expr &v : op->vectors) {
            visit_expr(v);
        }
    }
    void visit(const Internal::VectorReduce *op) override {
        visit_expr(op->value);
    }
};

}  // namespace

FuzzStats &FuzzStats::instance() {
    static FuzzStats inst;
    return inst;
}

void FuzzStats::set_enabled(bool enable, bool json) {
    is_enabled = enable;
    emit_json = json;
}

void FuzzStats::reset() {
    auto &d = stats_data();
    std::lock_guard<std::mutex> lock(d.mtx);
    d.iterations = 0;
    d.total_elapsed_ns = 0;
    d.exhausted_count = 0;
    d.iter_ns = ValueSummary{};
    d.fdp_bytes = ValueSummary{};
    d.counters.clear();
    d.values.clear();
}

void FuzzStats::count(const char *name, uint64_t delta) {
    if (!is_enabled) {
        return;
    }
    count(std::string(name), delta);
}

void FuzzStats::count(const std::string &name, uint64_t delta) {
    if (!is_enabled) {
        return;
    }
    auto &d = stats_data();
    std::lock_guard<std::mutex> lock(d.mtx);
    d.counters[name] += delta;
}

void FuzzStats::observe_value(const char *name, int64_t value) {
    if (!is_enabled) {
        return;
    }
    observe_value(std::string(name), value);
}

void FuzzStats::observe_value(const std::string &name, int64_t value) {
    if (!is_enabled) {
        return;
    }
    auto &d = stats_data();
    std::lock_guard<std::mutex> lock(d.mtx);
    d.values[name].observe(value);
}

void FuzzStats::observe_expr(const Expr &e) {
    if (!is_enabled || !e.defined()) {
        return;
    }
    ExprStatsVisitor v;
    v.visit_expr(e);

    auto &d = stats_data();
    std::lock_guard<std::mutex> lock(d.mtx);
    d.values["expr.unique_nodes"].observe(v.unique_nodes);
    d.values["expr.tree_visits"].observe(v.tree_visits);
    d.values["expr.depth"].observe(v.max_depth);
    for (const auto &[k, c] : v.node_counts) {
        d.counters[k] += c;
    }
    for (const auto &[k, c] : v.type_counts) {
        d.counters[k] += c;
    }
    for (const auto &[k, c] : v.lane_counts) {
        d.counters[k] += c;
    }
}

void FuzzStats::record_iteration(uint64_t elapsed_ns, size_t bytes_consumed, bool exhausted) {
    if (!is_enabled) {
        return;
    }
    auto &d = stats_data();
    std::lock_guard<std::mutex> lock(d.mtx);
    d.iterations++;
    d.total_elapsed_ns += elapsed_ns;
    d.iter_ns.observe(static_cast<int64_t>(elapsed_ns));
    if (bytes_consumed > 0) {
        d.fdp_bytes.observe(static_cast<int64_t>(bytes_consumed));
    }
    if (exhausted) {
        d.exhausted_count++;
    }
}

void FuzzStats::report(std::ostream &os) const {
    if (!is_enabled) {
        return;
    }
    auto &d = stats_data();
    std::lock_guard<std::mutex> lock(d.mtx);

    const double elapsed_s = static_cast<double>(d.total_elapsed_ns) / 1e9;
    const double exec_per_s = elapsed_s > 0.0 ? static_cast<double>(d.iterations) / elapsed_s : 0.0;

    if (emit_json) {
        os << "{\n"
           << "  \"iterations\": " << d.iterations << ",\n"
           << "  \"elapsed_s\": " << std::fixed << std::setprecision(4) << elapsed_s << ",\n"
           << "  \"exec_per_s\": " << std::fixed << std::setprecision(2) << exec_per_s << ",\n"
           << "  \"fdp_exhausted\": " << d.exhausted_count << ",\n"
           << "  \"iter_us\": {\"min\": " << (d.iter_ns.min_val / 1000)
           << ", \"p50\": " << (d.iter_ns.percentile(0.50) / 1000)
           << ", \"p90\": " << (d.iter_ns.percentile(0.90) / 1000)
           << ", \"p99\": " << (d.iter_ns.percentile(0.99) / 1000)
           << ", \"max\": " << (d.iter_ns.max_val / 1000) << "},\n"
           << "  \"counters\": {";
        bool first = true;
        for (const auto &[k, v] : d.counters) {
            os << (first ? "\n" : ",\n") << "    \"" << json_escape(k) << "\": " << v;
            first = false;
        }
        os << (first ? "},\n" : "\n  },\n") << "  \"values\": {";
        first = true;
        for (const auto &[k, s] : d.values) {
            os << (first ? "\n" : ",\n")
               << "    \"" << json_escape(k) << "\": {"
               << "\"count\": " << s.count
               << ", \"min\": " << s.min_val
               << ", \"p50\": " << s.percentile(0.50)
               << ", \"p90\": " << s.percentile(0.90)
               << ", \"p99\": " << s.percentile(0.99)
               << ", \"max\": " << s.max_val << "}";
            first = false;
        }
        os << (first ? "}\n}\n" : "\n  }\n}\n");
        return;
    }

    os << "=== Fuzz Stats ===\n"
       << "iterations:    " << d.iterations << "\n"
       << "elapsed_s:     " << std::fixed << std::setprecision(4) << elapsed_s << "\n"
       << "exec/s:        " << std::fixed << std::setprecision(1) << exec_per_s << "\n"
       << "iter_us:       min=" << (d.iter_ns.min_val / 1000)
       << " p50=" << (d.iter_ns.percentile(0.50) / 1000)
       << " p90=" << (d.iter_ns.percentile(0.90) / 1000)
       << " p99=" << (d.iter_ns.percentile(0.99) / 1000)
       << " max=" << (d.iter_ns.max_val / 1000) << "\n";
    if (d.fdp_bytes.count > 0 || d.exhausted_count > 0) {
        os << "fdp_exhausted: " << d.exhausted_count << "\n";
    }
    if (!d.counters.empty()) {
        os << "--- Counters ---\n";
        for (const auto &[k, v] : d.counters) {
            os << "  " << std::left << std::setw(32) << k << v << "\n";
        }
    }
    if (!d.values.empty()) {
        os << "--- Values ---\n";
        for (const auto &[k, s] : d.values) {
            os << "  " << std::left << std::setw(24) << k
               << " n=" << s.count
               << " min=" << s.min_val
               << " p50=" << s.percentile(0.50)
               << " p90=" << s.percentile(0.90)
               << " p99=" << s.percentile(0.99)
               << " max=" << s.max_val << "\n";
        }
    }
}

}  // namespace Halide
