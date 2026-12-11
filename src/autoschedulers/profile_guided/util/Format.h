#ifndef HALIDE_PROFILE_GUIDED_UTIL_FORMAT_H
#define HALIDE_PROFILE_GUIDED_UTIL_FORMAT_H

// Shared human-readable formatting helpers for explanations, tactic rationales, and diagnostics.

#include "HalidePlugin.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

inline std::string format_bytes(double bytes) {
    char buf[32];
    if (bytes < 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.0f B", bytes);
    } else if (bytes < 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    } else if (bytes < 1024.0 * 1024.0 * 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

inline std::string format_ratio(double r) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), r < 10.0 ? "%.1f" : "%.0f", r);
    return buf;
}

inline std::string format_ms(double ns) {
    char buf[32];
    const double ms = ns * 1e-6;
    std::snprintf(buf, sizeof(buf), ms < 0.1 ? "%.3f ms" : (ms < 10.0 ? "%.1f ms" : "%.0f ms"), ms);
    return buf;
}

inline std::string format_ms_value(double ms) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), ms < 0.1 ? "%.3f ms" : (ms < 10.0 ? "%.1f ms" : "%.0f ms"), ms);
    return buf;
}

inline std::string format_type_name(const Type &t) {
    std::string base = t.is_float() ? "float" : (t.is_uint() ? "uint" : (t.is_bool() ? "bool" : "int"));
    return t.is_bool() ? base : base + std::to_string(t.bits());
}

inline std::string join_strings(const std::vector<std::string> &items, const std::string &sep) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        out += (i ? sep : "") + items[i];
    }
    return out;
}

inline std::string format_names_list(const std::vector<std::string> &names, size_t max_names = 3) {
    std::vector<std::string> shown(names.begin(), names.begin() + (std::min)(names.size(), max_names));
    std::string out = join_strings(shown, ", ");
    if (names.size() > max_names) {
        out += " and " + std::to_string(names.size() - max_names) + " more";
    }
    return out;
}

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_UTIL_FORMAT_H
