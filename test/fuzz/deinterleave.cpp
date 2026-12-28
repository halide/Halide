#include "Halide.h"

#include "ExprInterpreter.h"
#include "fuzz_helpers.h"
#include "fuzz_minimize.h"
#include "random_expr_generator.h"

#include <iostream>
#include <string>

namespace {

using namespace Halide;
using namespace Halide::Internal;

ExprInterpreter::EvalValue random_var_value(FuzzingContext &fuzz, Type t, bool use_small) {
    ExprInterpreter::EvalValue val(t);
    if (t.is_bool()) {
        val.lanes[0] = static_cast<uint64_t>(fuzz.ConsumeBool() ? 1 : 0);
    } else if (t.is_int()) {
        int64_t v = use_small ?
                        static_cast<int64_t>(fuzz.ConsumeIntegralInRange<int32_t>(-128, 127)) :
                        static_cast<int64_t>(fuzz.ConsumeIntegral<int32_t>());
        val.lanes[0] = v;
    } else if (t.is_uint()) {
        uint64_t v = use_small ?
                         static_cast<uint64_t>(fuzz.ConsumeIntegralInRange<uint32_t>(0, 255)) :
                         static_cast<uint64_t>(fuzz.ConsumeIntegral<uint32_t>());
        val.lanes[0] = v;
    } else if (t.is_float()) {
        val.lanes[0] = static_cast<double>(fuzz.ConsumeIntegralInRange<int>(-32, 32)) * 0.25;
    }
    return val;
}

void populate_env(RandomExpressionGenerator &reg, ExprInterpreter &ei, bool use_small) {
    for (const auto &v : reg.fuzz_vars) {
        ei.var_env[v.name()] = random_var_value(reg.fuzz, Int(32), use_small);
    }
    for (const auto &[name, t] : reg.native_vars) {
        ei.var_env[name] = random_var_value(reg.fuzz, t, use_small);
    }
}

bool lane_equal(const ExprInterpreter::EvalValue &a, int lane_a,
                const ExprInterpreter::EvalValue &b, int lane_b) {
    if (a.type.element_of() != b.type.element_of()) {
        return false;
    }
    if (a.type.is_float()) {
        double va = std::get<double>(a.lanes[lane_a]);
        double vb = std::get<double>(b.lanes[lane_b]);
        if (std::isnan(va) && std::isnan(vb)) {
            return true;
        }
        if (std::isinf(va) && std::isinf(vb) && std::signbit(va) == std::signbit(vb)) {
            return true;
        }
        return std::abs(va - vb) <= 1e-5 * std::max(1.0, std::max(std::abs(va), std::abs(vb)));
    }
    return a.lanes[lane_a] == b.lanes[lane_b];
}

struct DeinterleaveOutputs {
    Expr flattened;
    Expr even;
    Expr odd;
    int lane_idx = 0;
    Expr single_lane;
};

SafeResult<DeinterleaveOutputs> run_passes(const Expr &e, int lane_idx) {
    DeinterleaveOutputs out;
    out.lane_idx = lane_idx;
    try {
        out.flattened = flatten_nested_ramps(e);
        if (e.type().lanes() >= 2 && e.type().lanes() % 2 == 0) {
            out.even = extract_even_lanes(e);
            out.odd = extract_odd_lanes(e);
        }
        if (e.type().lanes() >= 2) {
            out.single_lane = extract_lane(e, lane_idx % e.type().lanes());
        }
        return out;
    } catch (const Error &err) {
        std::cerr << "Deinterleave / FlattenNestedRamps threw on:\n"
                  << e << "\n"
                  << err.what() << "\n";
        return InternalError(err.what());
    }
}

bool check_deinterleave(RandomExpressionGenerator &reg, const Expr &e, int lane_idx, int samples, bool verbose) {
    if (e.type().lanes() < 2) {
        return true;
    }
    SafeResult<DeinterleaveOutputs> res = run_passes(e, lane_idx);
    if (res.failed()) {
        return false;
    }
    const DeinterleaveOutputs &out = res.value();

    // Type checks.
    if (out.flattened.type() != e.type()) {
        if (verbose) {
            std::cerr << "flatten_nested_ramps changed type: " << e.type() << " -> " << out.flattened.type() << "\n";
        }
        return false;
    }
    // Idempotency of flatten_nested_ramps.
    try {
        Expr flat2 = flatten_nested_ramps(out.flattened);
        if (!equal(out.flattened, flat2)) {
            if (verbose) {
                std::cerr << "flatten_nested_ramps not idempotent:\n  " << out.flattened << "\n  vs " << flat2 << "\n";
            }
            return false;
        }
    } catch (const Error &err) {
        if (verbose) {
            std::cerr << "Second flatten_nested_ramps threw: " << err.what() << "\n";
        }
        return false;
    }

    const int lanes = e.type().lanes();
    if (out.even.defined() && out.even.type() != e.type().with_lanes(lanes / 2)) {
        if (verbose) {
            std::cerr << "extract_even_lanes wrong type: " << out.even.type() << " vs expected " << e.type().with_lanes(lanes / 2) << "\n";
        }
        return false;
    }
    if (out.odd.defined() && out.odd.type() != e.type().with_lanes(lanes / 2)) {
        if (verbose) {
            std::cerr << "extract_odd_lanes wrong type: " << out.odd.type() << " vs expected " << e.type().with_lanes(lanes / 2) << "\n";
        }
        return false;
    }
    if (out.single_lane.defined() && out.single_lane.type() != e.type().element_of()) {
        if (verbose) {
            std::cerr << "extract_lane wrong type: " << out.single_lane.type() << " vs expected " << e.type().element_of() << "\n";
        }
        return false;
    }

    // Semantic verification lane-by-lane against ExprInterpreter.
    const int k = lane_idx % lanes;
    try {
        for (int s = 0; s < samples; s++) {
            ExprInterpreter ei;
            populate_env(reg, ei, s + 1 < samples);

            ExprInterpreter::EvalValue v_orig = ei.eval(e);
            if (v_orig.did_overflow) {
                continue;
            }

            ExprInterpreter::EvalValue v_flat = ei.eval(out.flattened);
            if (!v_flat.did_overflow) {
                for (int j = 0; j < lanes; j++) {
                    if (!lane_equal(v_orig, j, v_flat, j)) {
                        if (verbose) {
                            std::cerr << "flatten_nested_ramps mismatch at lane " << j << ":\n"
                                      << "  orig: " << e << " -> " << v_orig << "\n"
                                      << "  flat: " << out.flattened << " -> " << v_flat << "\n";
                        }
                        return false;
                    }
                }
            }

            if (out.even.defined()) {
                ExprInterpreter::EvalValue v_even = ei.eval(out.even);
                if (!v_even.did_overflow) {
                    for (int j = 0; j < lanes / 2; j++) {
                        if (!lane_equal(v_orig, 2 * j, v_even, j)) {
                            if (verbose) {
                                std::cerr << "extract_even_lanes mismatch at lane " << j << " (orig lane " << (2 * j) << "):\n"
                                          << "  orig: " << e << " -> " << v_orig << "\n"
                                          << "  even: " << out.even << " -> " << v_even << "\n";
                            }
                            return false;
                        }
                    }
                }
            }

            if (out.odd.defined()) {
                ExprInterpreter::EvalValue v_odd = ei.eval(out.odd);
                if (!v_odd.did_overflow) {
                    for (int j = 0; j < lanes / 2; j++) {
                        if (!lane_equal(v_orig, 2 * j + 1, v_odd, j)) {
                            if (verbose) {
                                std::cerr << "extract_odd_lanes mismatch at lane " << j << " (orig lane " << (2 * j + 1) << "):\n"
                                          << "  orig: " << e << " -> " << v_orig << "\n"
                                          << "  odd:  " << out.odd << " -> " << v_odd << "\n";
                            }
                            return false;
                        }
                    }
                }
            }

            if (out.single_lane.defined()) {
                ExprInterpreter::EvalValue v_lane = ei.eval(out.single_lane);
                if (!v_lane.did_overflow && !lane_equal(v_orig, k, v_lane, 0)) {
                    if (verbose) {
                        std::cerr << "extract_lane(" << k << ") mismatch:\n"
                                  << "  orig: " << e << " -> " << v_orig << "\n"
                                  << "  lane: " << out.single_lane << " -> " << v_lane << "\n";
                    }
                    return false;
                }
            }
        }
    } catch (const Error &err) {
        if (verbose) {
            std::cerr << "ExprInterpreter threw on deinterleave output:\n"
                      << "  orig: " << e << "\n"
                      << "  flat: " << out.flattened << "\n"
                      << "  even: " << out.even << "\n"
                      << "  odd:  " << out.odd << "\n"
                      << "  lane(" << k << "): " << out.single_lane << "\n"
                      << err.what() << "\n";
        }
        return false;
    }

    return true;
}

}  // namespace

FUZZ_TEST(deinterleave, FuzzingContext &fuzz) {
    RandomExpressionGenerator reg{fuzz};
    reg.fuzz_types = {UInt(1), UInt(8), UInt(16), UInt(32), Int(8), Int(16), Int(32)};
    reg.gen_shuffles = true;
    reg.gen_vector_reduce = true;
    reg.gen_reinterpret = true;
    reg.gen_broadcast_of_vector = true;
    reg.gen_ramp_of_vector = true;
    reg.gen_let = true;
    reg.gen_dag_reuse = true;
    reg.gen_intrinsics = true;

    int width = fuzz.PickValueInArray({2, 4, 6, 8});
    int lane_idx = fuzz.ConsumeIntegralInRange<int>(0, width - 1);
    Expr test = reg.random_expr(reg.random_type(width), 5);

    if (!check_deinterleave(reg, test, lane_idx, 3, true)) {
        Expr minimal = minimize_failing_expr(test, [&](const Expr &cand) {
            return cand.type().lanes() >= 2 && !check_deinterleave(reg, cand, lane_idx, 20, false);
        });
        check_deinterleave(reg, minimal, lane_idx, 20, true);
        print_expr_repro(std::cerr, minimal);
        return 1;
    }

    return 0;
}
