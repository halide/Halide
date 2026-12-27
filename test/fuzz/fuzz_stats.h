#ifndef HALIDE_FUZZ_STATS_H_
#define HALIDE_FUZZ_STATS_H_

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>

namespace Halide {

struct Expr;

/** Lightweight, zero-overhead-when-disabled telemetry for fuzz harnesses.
 * Enable via `-stats` (or `-stats=json`) on the standalone fuzz runner. */
class FuzzStats {
public:
    static FuzzStats &instance();

    bool enabled() const {
        return is_enabled;
    }

    bool json_mode() const {
        return emit_json;
    }

    void set_enabled(bool enable, bool json = false);
    void reset();

    void count(const char *name, uint64_t delta = 1);
    void count(const std::string &name, uint64_t delta = 1);
    void observe_value(const char *name, int64_t value);
    void observe_value(const std::string &name, int64_t value);

    /** Record structural metrics (node count, unique nodes, depth, IRNodeType
     * and Type distributions) for a generated Halide Expr. */
    void observe_expr(const Expr &e);

    void record_iteration(uint64_t elapsed_ns, size_t bytes_consumed, bool exhausted);
    void report(std::ostream &os) const;

private:
    FuzzStats() = default;

    bool is_enabled = false;
    bool emit_json = false;
};

}  // namespace Halide

#endif  // HALIDE_FUZZ_STATS_H_
