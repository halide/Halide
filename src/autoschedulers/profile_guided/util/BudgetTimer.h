#ifndef HALIDE_PROFILE_GUIDED_UTIL_BUDGET_TIMER_H
#define HALIDE_PROFILE_GUIDED_UTIL_BUDGET_TIMER_H

// Monotonic wall-clock countdown timer used to enforce search and batch budgets.

#include <chrono>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

class BudgetTimer {
    std::chrono::steady_clock::time_point start_time_;
    double budget_sec_;

public:
    explicit BudgetTimer(double budget_sec)
        : start_time_(std::chrono::steady_clock::now()),
          budget_sec_(budget_sec) {
    }

    double elapsed_sec() const {
        auto now = std::chrono::steady_clock::now();
        return std::chrono::duration<double>(now - start_time_).count();
    }

    double remaining_sec() const {
        double rem = budget_sec_ - elapsed_sec();
        return rem > 0.0 ? rem : 0.0;
    }

    bool expired(double reserve_sec = 0.0) const {
        return elapsed_sec() + reserve_sec >= budget_sec_;
    }
};

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_UTIL_BUDGET_TIMER_H
