#ifndef HALIDE_PROFILE_GUIDED_HARDWARE_CALIBRATION_H
#define HALIDE_PROFILE_GUIDED_HARDWARE_CALIBRATION_H

// Micro-benchmarks that calibrate per-target cost constants by JIT-compiling and timing tiny
// pipelines. Each is measured once per process and target, and is 0 when the host cannot run
// `target` code.

#include "HalidePlugin.h"

#include <cstdint>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace ProfileGuided {

// Per-call cost of a large intermediate buffer on `target` beyond computing it (CPU first-touch
// page faults or unpooled GPU device-buffer allocations such as Metal `MTLBuffer`s), measured with
// a producer/consumer micro-pipeline.
double intermediate_alloc_ns_per_byte(const Target &target);

// Per-kernel dispatch overhead (ns) on GPU targets, measured with a tiny 1-kernel vs 2-kernel
// micro-pipeline; 0 on CPU targets.
double gpu_kernel_launch_ns(const Target &target);

// Sustained ALU+load throughput (ops/ns, counted like `OpCounts::total_alu_ops() + loads`) of
// parallel vectorized CPU or tiled GPU stencil code on cache/L2-resident data, measured with a
// 3x3 float stencil.
double sustained_stencil_gops(const Target &target);

// Sustained STREAM-scale DRAM bandwidth (GB/s) on `target` over a working set exceeding
// `llc_bytes`, measured with a parallel vectorized / GPU-tiled scale kernel.
double sustained_dram_bandwidth_gbps(const Target &target, uint64_t llc_bytes = 0);

}  // namespace ProfileGuided
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide

#endif  // HALIDE_PROFILE_GUIDED_HARDWARE_CALIBRATION_H
