// Golden snapshot test for the deterministic (timer-free) phases of the ProfileGuided autoscheduler.
//
// For every (fixture, fixed target) pair this test records, as stable text:
//   - the full FuncGraphInfo analysis (nodes, stages, algebra, edges, fusion cuts, subgraphs),
//   - the emitted baseline and analytical-seed schedules,
//   - the Phase 2 enumerated candidates with their prune decisions and the ranked pools,
//   - the cross-target analytical-roofline winner (rank 0 of every pool, grafted),
//   - the tactic move fingerprints proposed by the default and CEGAR registries.
// A per-target HardwareModel dump is recorded separately. Hardware is always loaded from
// checked-in JSON profiles, so results never depend on the machine running the test.
//
// Set PGAS_UPDATE_GOLDEN=1 to rewrite the snapshots, and PGAS_GOLDEN_FILTER=<substring> to
// restrict the run to matching snapshot names.

#include "Config.h"
#include "analysis/Analyzer.h"
#include "analysis/ProxyTrace.h"
#include "hardware/Model.h"
#include "hardware/Profile.h"
#include "runner/Protocol.h"
#include "runner/Runner.h"
#include "schedule/Emitter.h"
#include "schedule/Schedule.h"
#include "search/Pruner.h"
#include "synthesis/Candidates.h"
#include "tactics/Tactics.h"
#include "util/Json.h"

#include "analytical_seed.h"
#include "child_process.h"
#include "golden_fixtures.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#ifndef PGAS_GOLDEN_DIR
#error "PGAS_GOLDEN_DIR must point at test/autoschedulers/profile_guided/golden"
#endif
#ifndef PGAS_SOURCE_DIR
#error "PGAS_SOURCE_DIR must point at src/autoschedulers/profile_guided"
#endif

using namespace Halide;
using namespace Halide::Internal::Autoscheduler::ProfileGuided;
using pgas_golden::Fixture;
using pgas_golden::GoldenTarget;

namespace {

namespace fs = std::filesystem;

std::string fmt_double(double v, const char *spec = "%.6g") {
    char buf[64];
    std::snprintf(buf, sizeof(buf), spec, v);
    return buf;
}

std::string hex64(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string b(bool v) {
    return v ? "1" : "0";
}

template<typename T>
std::string join(const std::vector<T> &v) {
    std::ostringstream o;
    o << "[";
    for (size_t i = 0; i < v.size(); ++i) {
        o << (i ? "," : "") << v[i];
    }
    o << "]";
    return o.str();
}

std::string join_bools(const std::vector<bool> &v) {
    std::string s = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        s += (i ? "," : "");
        s += v[i] ? "1" : "0";
    }
    return s + "]";
}

std::string type_str(const Type &t) {
    std::ostringstream o;
    o << t;
    return o.str();
}

// ---------------------------------------------------------------------------------------------
// FuncGraphInfo dump
// ---------------------------------------------------------------------------------------------

void dump_dim(std::ostream &o, const DimBound &d) {
    o << d.var << "{min=" << d.min_est << ",ext=" << d.extent_est << ",const=" << b(d.is_constant)
      << ",rvar=" << b(d.is_rvar) << "}";
}

void dump_dims(std::ostream &o, const std::vector<DimBound> &dims) {
    o << "[";
    for (size_t i = 0; i < dims.size(); ++i) {
        if (i) {
            o << ", ";
        }
        dump_dim(o, dims[i]);
    }
    o << "]";
}

void dump_relation(std::ostream &o, const std::string &indent, const AccessRelation &r) {
    o << indent << "relation producer_dims=" << r.producer_dims << " consumer_pure_dims=" << r.consumer_pure_dims
      << " consumer_rvars=" << r.consumer_rvars << " call_sites=" << r.call_site_count << "\n";
    for (size_t i = 0; i < r.dims.size(); ++i) {
        const DimRelation &d = r.dims[i];
        o << indent << "  dim[" << i << "] kind=" << static_cast<int>(d.kind) << " ord=" << d.var_ordinal
          << " dep_rvar=" << b(d.depends_on_rvar) << " mask=" << d.var_dep_mask << " scale=" << d.scale_num
          << "/" << d.scale_den << " off=[" << d.min_offset << "," << d.max_offset << "] phase=" << d.phase_period
          << " distinct=" << d.distinct_exprs << "\n";
    }
}

void dump_algebra(std::ostream &o, const std::string &indent, const StageAlgebra &a) {
    const OpSpectrum &s = a.ops;
    o << indent << "spectrum fp32=" << s.fp32_ops << " fp16=" << s.fp16_ops << " i32=" << s.int32_ops
      << " narrow=" << s.narrow_int_ops << " wmacc=" << s.widening_macc_ops << " transc=" << s.transcendental_ops
      << " select=" << s.select_ops << " loads=" << s.loads << " stores=" << s.stores
      << " min_elem_bytes=" << s.min_elem_bytes << "\n";
    if (a.contraction) {
        const ContractionTrait &c = *a.contraction;
        o << indent << "contraction op=" << static_cast<int>(c.op) << " assoc=" << b(c.associative)
          << " comm=" << b(c.commutative) << " mma=" << b(c.is_bilinear_mma) << " lhs=" << type_str(c.lhs_type)
          << " rhs=" << type_str(c.rhs_type) << " acc=" << type_str(c.acc_type) << "\n";
    }
    if (a.scatter) {
        o << indent << "scatter tileable=" << join(a.scatter->pure_tileable_dims) << " assoc=" << b(a.scatter->associative)
          << " comm=" << b(a.scatter->commutative) << "\n";
    }
    if (a.scan) {
        o << indent << "scan\n";
    }
    const BranchFoldTrait &bf = a.branch_folding;
    o << indent << "branch id_wrapper=" << b(bf.is_identity_image_wrapper) << " select_mux=" << b(bf.has_select_or_mux)
      << " select_mux_only=" << b(bf.is_pure_select_mux_only) << "\n";
}

void dump_func_graph(std::ostream &o, const FuncGraphInfo &dag) {
    o << "== func_graph ==\n";
    o << "nodes=" << dag.nodes.size() << " subgraphs=" << dag.subgraphs.size()
      << " max_pyramid_depth=" << dag.max_pyramid_depth << "\n";
    o << "inferred_args=[";
    for (size_t i = 0; i < dag.inferred_args.size(); ++i) {
        const Argument &a = dag.inferred_args[i];
        o << (i ? ", " : "") << a.name << ":" << static_cast<int>(a.kind) << ":" << type_str(a.type) << ":"
          << static_cast<int>(a.dimensions);
    }
    o << "]\n";
    o << "structural_scalar_params=[";
    bool first = true;
    for (const std::string &s : dag.structural_scalar_params) {
        o << (first ? "" : ",") << s;
        first = false;
    }
    o << "] structural_buffer_dims=[";
    first = true;
    for (const auto &[name, dim] : dag.structural_buffer_dims) {
        o << (first ? "" : ",") << name << "." << dim;
        first = false;
    }
    o << "]\n";

    for (const FuncNode &n : dag.nodes) {
        o << "node[" << n.topo_index << "] " << n.name << "\n";
        o << "  flags output=" << b(n.is_output) << " extern=" << b(n.is_extern) << " wrapper=" << b(n.is_wrapper)
          << " can_inline=" << b(n.can_be_inlined) << " explicit_bounds=" << b(n.has_explicit_bounds_or_estimates)
          << " pure_undef=" << b(n.is_pure_undef) << " round_up_safe=" << b(n.round_up_safe)
          << " prefer_inline=" << b(n.prefer_inline) << "\n";
        o << "  pure_args=" << join(n.pure_args) << " tuple=" << n.num_tuple_elements << " types=[";
        for (size_t i = 0; i < n.output_types.size(); ++i) {
            o << (i ? "," : "") << type_str(n.output_types[i]);
        }
        o << "] bytes_per_point=" << n.bytes_per_point << " min_ast_elem_bytes=" << n.min_ast_elem_bytes << "\n";
        o << "  root_bounds=";
        dump_dims(o, n.root_bounds);
        o << " points=" << n.estimated_root_points << " bytes=" << n.estimated_root_bytes << "\n";
        o << "  producers=" << join(n.producers) << " consumers=" << join(n.consumers) << "\n";
        o << "  cut=" << b(n.is_structural_cut) << " cut_reason=\"" << to_string(n.cut_reason) << "\" subgraph=" << n.subgraph_id
          << " octave=" << n.pyramid_octave << " reuse_lane=" << n.preferred_reuse_lane_dim
          << " nonwrapper_rvar_producer=" << b(n.has_nonwrapper_rvar_producer) << "\n";
        o << "  align_q=" << n.align_quantum_x << "x" << n.align_quantum_y << " phase=" << join(n.phase_period_per_dim)
          << " interleaved_stride=" << b(n.has_interleaved_output_stride)
          << " clamp_select=" << b(n.has_boundary_clamp_select)
          << " slice_indep_pyr=" << b(n.has_slice_independent_pyramid) << "\n";
        o << "  recompute_ns=" << fmt_double(n.recompute_ns) << " materialize_ns=" << fmt_double(n.materialize_ns)
          << "\n";
        for (const StageAnalysis &s : n.stages) {
            o << "  stage[" << s.stage_index << "] pure=" << b(s.is_pure) << " pure_dims=";
            dump_dims(o, s.pure_dims);
            o << " rvars=";
            dump_dims(o, s.rvars);
            o << "\n";
            o << "    ops int=" << s.ops.int_ops << " float=" << s.ops.float_ops << " narrow=" << s.ops.narrow_ops
              << " transc=" << s.ops.transcendental_ops << " loads=" << s.ops.loads << " stores=" << s.ops.stores
              << "\n";
            o << "    scatter=" << b(s.has_scatter_store) << " seq_self_dep=" << b(s.has_sequential_self_dep)
              << " transposed=" << b(s.has_transposed_access) << " rvar_bound_producer=" << b(s.has_rvar_bound_producer)
              << " pure_inv_rvar_ctrl=" << b(s.has_pure_invariant_rvar_control) << " mux_branch=" << s.rvar_mux_branch_factor
              << " stride1_dim=" << s.preferred_stride1_dim << " reuse_lane=" << s.reuse_lane_dim
              << " partners=" << join(s.broadcast_partner_dims) << " live_ssa=" << s.live_ssa_values
              << " pure_par=" << s.pure_parallelism_est << " rvar_assoc=" << join_bools(s.rvar_is_associative) << "\n";
            dump_algebra(o, "    ", s.algebra);
        }
        for (const EdgeFootprint &e : n.incoming_edges) {
            o << "  edge " << e.producer_name << " -> " << e.consumer_name << "[s" << e.consumer_stage << "]"
              << " pointwise=" << b(e.is_pointwise) << " sep_x=" << b(e.is_separable_x) << " sep_y=" << b(e.is_separable_y)
              << " gather=" << b(e.has_data_dependent_gather) << " down=" << b(e.is_downsample) << " up=" << b(e.is_upsample)
              << " rvar_to_pure=" << b(e.binds_rvar_to_pure_dim) << " sites=" << e.call_site_count
              << " decim=" << e.decimation_factor << " scale=" << e.scale_num << "/" << e.scale_den
              << " span=" << join(e.stencil_span_per_dim) << " dd_dims=" << join_bools(e.data_dependent_dims)
              << " distinct=" << join(e.distinct_index_exprs_per_dim) << "\n";
            dump_relation(o, "    ", e.relation);
        }
    }
    for (const Subgraph &sg : dag.subgraphs) {
        o << "subgraph[" << sg.id << "] funcs=" << join(sg.func_indices) << " root_cuts=" << join(sg.root_cut_func_indices)
          << " ext_producers=" << join(sg.external_producer_indices) << "\n";
    }
}

// ---------------------------------------------------------------------------------------------
// HardwareModel dump
// ---------------------------------------------------------------------------------------------

std::string dump_hardware_model(const GoldenTarget &gt, const HardwareModel &hm) {
    std::ostringstream o;
    o << "# target=" << gt.target << " hw_profile=" << gt.hw_profile << "\n";
    const HardwareCapabilities &c = hm.caps;
    o << "caps is_gpu=" << b(c.is_gpu) << " gpu_lanes=" << b(c.supports_gpu_lanes) << " cpu_threads=" << b(c.supports_cpu_threads)
      << " cuda_max_regs=" << b(c.supports_cuda_max_registers) << " tensor_cores=" << b(c.supports_gpu_tensor_cores)
      << " capacity_fusion=" << b(c.prefers_capacity_driven_gpu_fusion) << " portable_wg_cap=" << b(c.portable_gpu_workgroup_cap)
      << " sanitizer=" << b(c.sanitizer_active) << " max_shader_lanes=" << c.max_shader_vector_lanes
      << " max_wg_threads=" << c.max_gpu_workgroup_threads << " warp=" << c.warp_width << "\n";
    o << "atomic_types=[";
    for (size_t i = 0; i < c.supported_atomic_types.size(); ++i) {
        o << (i ? "," : "") << type_str(c.supported_atomic_types[i]);
    }
    o << "]\n";
    for (const ComputeUnitSpec &u : c.compute_units) {
        o << "unit " << u.id << " kind=" << static_cast<int>(u.kind) << " scope=" << static_cast<int>(u.scope)
          << " mma=" << b(u.requires_bilinear_mma) << " lhs=[";
        for (size_t i = 0; i < u.supported_lhs_types.size(); ++i) {
            o << (i ? "," : "") << type_str(u.supported_lhs_types[i]);
        }
        o << "] acc=[";
        for (size_t i = 0; i < u.supported_acc_types.size(); ++i) {
            o << (i ? "," : "") << type_str(u.supported_acc_types[i]);
        }
        o << "] tile=" << u.tile_m << "x" << u.tile_n << "x" << u.tile_k << " vbits=" << u.vector_bits
          << " regs=" << u.register_count << " tput=" << fmt_double(u.throughput_ops_per_ns)
          << " min_alu=" << u.min_stage_alu_ops << " profiler_ok=" << b(u.compatible_with_profiler)
          << " codegen=" << b(u.enabled_in_halide_codegen) << "\n";
    }
    for (const AsyncCopySpec &a : c.async_copy_units) {
        o << "async " << a.id << " mem=" << a.memory_type << " bytes=" << join(a.transaction_bytes)
          << " unpred=" << b(a.requires_unpredicated_bounds) << " const_mod=" << b(a.requires_constant_dim0_modulus) << "\n";
    }
    for (const MemoryTierSpec &t : hm.memory.tiers) {
        o << "tier " << t.name << " id=" << static_cast<int>(t.tier) << " mem=" << t.halide_mem_type
          << " scope=" << static_cast<int>(t.scope) << " cap=" << t.capacity_bytes << " util=" << fmt_double(t.utilization_cap)
          << " budget=" << t.effective_budget_bytes() << " line=" << t.line_or_bank_bytes << " banks=" << t.num_banks_or_sets
          << " packed=" << b(t.liveness_interval_packed) << " const_ext=" << b(t.requires_constant_extents) << "\n";
    }
    const CostModelParams &k = hm.costs;
    o << "costs dram=" << fmt_double(k.dram_bw_bytes_per_ns) << " slc=" << fmt_double(k.slc_bw_bytes_per_ns)
      << " l2=" << fmt_double(k.l2_bw_bytes_per_ns) << " l1=" << fmt_double(k.l1_bw_bytes_per_ns)
      << " alu=" << fmt_double(k.sustained_alu_ops_per_ns) << " alloc=" << fmt_double(k.alloc_ns_per_byte)
      << " launch=" << fmt_double(k.launch_or_barrier_ns) << " dispatch=" << fmt_double(k.per_task_dispatch_ns)
      << " inline_penalty=" << fmt_double(k.ast_inline_compile_penalty_ns_per_op)
      << " gather_miss=" << fmt_double(k.gather_cache_miss_multiplier) << " strided_simd=" << fmt_double(k.strided_simd_penalty)
      << " hist_simd=" << fmt_double(k.histogram_simd_penalty) << "\n";
    return o.str();
}

// ---------------------------------------------------------------------------------------------
// Per-(fixture, target) snapshot
// ---------------------------------------------------------------------------------------------

double total_roofline_ns(const ScheduleTree &tree) {
    double sum = 0.0;
    for (const FuncScheduleSpec &spec : tree.funcs) {
        if (spec.placement != PlacementKind::ComputeInline) {
            sum += spec.est_roofline_ns;
        }
    }
    return sum;
}

// Compact, human-readable summary of the directives a tree uses, printed next to structural
// hashes so snapshot diffs show what changed.
std::string tree_signature(const ScheduleTree &tree) {
    std::map<std::string, int> c;
    for (const FuncScheduleSpec &f : tree.funcs) {
        static const char *placements[] = {"inline", "root", "at", "store_at"};
        c[placements[static_cast<int>(f.placement)]]++;
        for (const StagingSpec &v : f.stagings) {
            static const char *kinds[] = {"wrap_edge", "self_wrap_root", "split_cone", "factor_reduction"};
            c[kinds[static_cast<int>(v.kind)]]++;
        }
        if (f.memory_type != MemoryType::Auto) {
            std::ostringstream m;
            m << "mem_" << f.memory_type;
            c[m.str()]++;
        }
        for (const TargetDirective &d : f.target_directives) {
            c["fdir" + std::to_string(static_cast<int>(d.kind))]++;
        }
        c["fold"] += f.fold_storage.has_value();
        c["specialize"] += static_cast<int>(f.total_guard_atoms());
        c["compute_with"] += !f.compute_with_func.empty();
        c["hoist"] += f.hoist_storage;
        c["async"] += f.async_producer;
        c["max_regs"] += f.max_registers() > 0;
        c["bound"] += static_cast<int>(f.bound_extents.size());
        c["storage_order"] += !f.storage_order.empty();
        c["align"] += f.align_modulus > 0;
        for (const StageScheduleSpec &st : f.stages) {
            c["rfactor"] += st.rfactor.enabled;
            c["atomic"] += st.use_atomic;
            c["sme_streaming"] += !st.sme_streaming_var().empty();
            c["prefetch"] += static_cast<int>(st.prefetches.size());
            c["fuse"] += static_cast<int>(st.fuses.size());
            for (const TargetDirective &d : st.target_directives) {
                c["sdir" + std::to_string(static_cast<int>(d.kind))]++;
            }
            for (const LoopBinding &lb : st.bindings) {
                static const char *ann[] = {"serial", "vec", "par", "unroll", "block", "thread", "lane"};
                if (lb.annotation != LoopAnnotation::Serial) {
                    c[ann[static_cast<int>(lb.annotation)]]++;
                }
            }
        }
    }
    std::string out;
    for (const auto &[k, v] : c) {
        if (v != 0) {
            out += (out.empty() ? "" : " ") + k + "=" + std::to_string(v);
        }
    }
    return "{" + out + "}";
}

void dump_schedule(std::ostream &o, const std::string &title, const ScheduleTree &tree, const FuncGraphInfo &dag,
                   const Target &target) {
    o << "== " << title << " hash=" << hex64(tree.structural_hash()) << " " << tree_signature(tree) << " ==\n";
    o << emit_schedule_source(tree, dag, target);
    o << "\n";
}

void dump_moves(std::ostream &o, const std::string &title, const std::vector<ScheduleMove> &moves) {
    std::vector<std::tuple<std::string, std::string, uint64_t, std::string, std::string>> rows;
    rows.reserve(moves.size());
    for (const ScheduleMove &m : moves) {
        rows.emplace_back(m.tactic_name, m.target_func, m.candidate.structural_hash(),
                          fmt_double(m.estimated_delta_ns, "%.4g"), tree_signature(m.candidate));
    }
    std::sort(rows.begin(), rows.end());
    o << "== " << title << " moves=" << rows.size() << " ==\n";
    for (const auto &[name, func, hash, delta, sig] : rows) {
        o << name << " func=" << func << " hash=" << hex64(hash) << " delta=" << delta << " " << sig << "\n";
    }
}

// Deterministic stand-in for profiler counters: every materialized Func gets counters derived
// from its static size, and the three most expensive become the bottlenecks.
std::map<std::string, FuncProfileMetrics> synthetic_telemetry(const FuncGraphInfo &dag, const ScheduleTree &tree,
                                                              std::vector<int> *bottlenecks) {
    std::map<std::string, FuncProfileMetrics> out;
    std::vector<std::pair<double, int>> ranked;
    for (const FuncScheduleSpec &spec : tree.funcs) {
        const FuncNode *node = dag.find_node(spec.func_name);
        if (node == nullptr || node->is_extern || spec.placement == PlacementKind::ComputeInline) {
            continue;
        }
        const uint64_t points = static_cast<uint64_t>(std::max<int64_t>(1, node->estimated_root_points));
        bool gathers = false;
        for (const EdgeFootprint &e : node->incoming_edges) {
            gathers = gathers || e.has_data_dependent_gather;
        }
        FuncProfileMetrics m;
        m.func_name = node->name;
        m.time_ns = static_cast<double>(points) * static_cast<double>(node->stages.size()) * 0.5;
        m.memory_peak = static_cast<uint64_t>(std::max<int64_t>(0, node->estimated_root_bytes));
        m.memory_total = m.memory_peak;
        m.num_allocs = 1;
        m.avg_active_threads = 4.0;
        m.parallel_loops = 1;
        m.parallel_tasks = 64;
        m.points_required_at_root = points;
        m.points_computed = points + points / 8;
        m.scalar_loads = points / 8;
        m.vector_loads = points / 4;
        m.gathers = gathers ? points / 2 : 0;
        m.bytes_loaded = points * static_cast<uint64_t>(node->bytes_per_point) * 2;
        m.vector_stores = points / 4;
        m.bytes_stored = points * static_cast<uint64_t>(node->bytes_per_point);
        m.realizations = 1;
        m.productions = 1;
        out[node->name] = m;
        ranked.emplace_back(-m.time_ns, node->topo_index);
    }
    std::sort(ranked.begin(), ranked.end());
    for (size_t i = 0; i < ranked.size() && i < 3; ++i) {
        bottlenecks->push_back(ranked[i].second);
    }
    return out;
}

std::string snapshot_case(const Fixture &fx, Pipeline &pipeline, const GoldenTarget &gt, const HardwareProfile &hw) {
    const Target target(gt.target);
    const TuningConfig tuning;
    const Options options;
    const TraceReport trace;
    std::ostringstream o;
    o << "# fixture=" << fx.name << " target=" << gt.target << " hw_profile=" << gt.hw_profile
      << " seed=" << options.seed << "\n";

    const FuncGraphInfo dag = analyze_func_graph(pipeline, target, hw, tuning);
    dump_func_graph(o, dag);

    const ScheduleTree baseline = generate_baseline_schedule(dag, target, hw, tuning);
    dump_schedule(o, "baseline", baseline, dag, target);

    const HardwareModel hm = HardwareModel::from_profile(target, hw, tuning);
    const pgas_golden::AnalyticalSeed seed = pgas_golden::analytical_seed(dag, target, hm, tuning);
    o << "analytical_seed_score_ns=" << fmt_double(seed.score_ns, "%.4g") << "\n";
    dump_schedule(o, "analytical_seed", seed.tree, dag, target);

    // Phase 2, mirroring SearchDriver's `build_subgraph_candidate_pools`.
    const int num_subgraphs = dag.subgraphs.empty() ? 1 : static_cast<int>(dag.subgraphs.size());
    const int raw_limit = std::max(options.num_candidates * 4, 64);
    std::vector<ScheduleTree> rank0_per_sg;
    for (int s = 0; s < num_subgraphs; ++s) {
        const uint64_t sg_seed = options.seed ^ (static_cast<uint64_t>(s + 1) * 0x9e3779b97f4a7c15ULL);
        const int sg_nodes = s < static_cast<int>(dag.subgraphs.size()) ?
                                 static_cast<int>(dag.subgraphs[s].func_indices.size()) :
                                 8;
        const int sg_raw_limit = (num_subgraphs >= 8 && sg_nodes <= 4) ? std::min(raw_limit, 24) : raw_limit;
        std::vector<ScheduleTree> raw = enumerate_subgraph_candidates(
            dag, trace, s, target, hw, sg_raw_limit, sg_seed, tuning, nullptr, &baseline);
        o << "== phase2 subgraph " << s << " raw=" << raw.size() << " ==\n";
        for (size_t i = 0; i < raw.size(); ++i) {
            ScheduleTree probe = raw[i];
            const PruneDecision d = evaluate_and_prune_subgraph(probe, dag, trace, s, target, hw,
                                                                options.memory_limit_bytes, tuning);
            o << "raw[" << i << "] hash=" << hex64(raw[i].structural_hash()) << " " << tree_signature(raw[i])
              << " feasible=" << b(d.feasible)
              << " tlb_repair=" << b(d.repaired_tlb) << " roofline_ns=" << fmt_double(d.roofline_lower_bound_ns, "%.4g");
            if (!d.reject_reason.empty()) {
                o << " reject=" << d.reject_reason;
            }
            o << "\n";
        }
        SubgraphPruneStats stats;
        std::vector<ScheduleTree> ranked = filter_and_rank_candidates(
            std::move(raw), dag, trace, s, target, hw, options.num_candidates, options.memory_limit_bytes, tuning,
            &stats);
        if (ranked.empty()) {
            ranked.push_back(baseline);
        }
        o << "ranked=" << ranked.size() << " unique=" << stats.unique_count << " feasible=" << stats.feasible_count
          << " soft_fallback=" << b(stats.soft_fallback_used) << "\n";
        for (const auto &[reason, count] : stats.reject_histogram) {
            o << "reject_histogram " << reason << "=" << count << "\n";
        }
        o << "archetypes=" << join(stats.selected_archetypes) << "\n";
        for (size_t i = 0; i < ranked.size(); ++i) {
            o << "ranked[" << i << "] hash=" << hex64(ranked[i].structural_hash()) << " " << tree_signature(ranked[i])
              << " roofline_ns=" << fmt_double(total_roofline_ns(ranked[i]), "%.4g") << "\n";
        }
        rank0_per_sg.push_back(std::move(ranked[0]));
    }
    const ScheduleTree winner = dag.subgraphs.empty() ? rank0_per_sg[0] : graft_subgraph_schedules(dag, rank0_per_sg);
    o << "roofline_winner_ns=" << fmt_double(total_roofline_ns(winner), "%.4g") << "\n";
    dump_schedule(o, "roofline_winner", winner, dag, target);

    const TacticContext ctx = TacticContext{dag, nullptr, target, hm, tuning}.with_baseline(&baseline);
    dump_moves(o, "default_registry(analytical_seed)",
               TacticRegistry::default_registry().propose_legal_moves(ctx, seed.tree));

    // The CEGAR registry is driven by profiler telemetry; feed it synthetic, deterministic
    // counters so its proposal logic is still pinned.
    std::vector<int> bottlenecks;
    const std::map<std::string, FuncProfileMetrics> telemetry = synthetic_telemetry(dag, winner, &bottlenecks);
    o << "synthetic_bottlenecks=" << join(bottlenecks) << "\n";
    const TacticContext cegar_ctx = ctx.with_telemetry(&telemetry).with_bottlenecks(&bottlenecks);
    dump_moves(o, "cegar_registry_raw(roofline_winner)",
               TacticRegistry::default_registry().propose_raw_moves(cegar_ctx, winner, TacticTrigger::Cegar));
    return o.str();
}

// ---------------------------------------------------------------------------------------------
// Invariants
// ---------------------------------------------------------------------------------------------

void compare_json(const JsonValue &lhs, const JsonValue &rhs, const std::string &path, std::vector<std::string> &diffs) {
    const JsonValue &a = lhs;
    const JsonValue &c = rhs;
    if (a.type != c.type) {
        diffs.push_back(path + ": type mismatch");
        return;
    }
    switch (a.type) {
    case JsonType::Number:
        if (std::abs(a.num_val - c.num_val) > 1e-9 * std::max(1.0, std::abs(a.num_val))) {
            diffs.push_back(path + ": " + fmt_double(a.num_val, "%.17g") + " != " + fmt_double(c.num_val, "%.17g"));
        }
        break;
    case JsonType::Bool:
        if (a.bool_val != c.bool_val) {
            diffs.push_back(path + ": bool mismatch");
        }
        break;
    case JsonType::String:
        if (a.str_val != c.str_val) {
            diffs.push_back(path + ": \"" + a.str_val + "\" != \"" + c.str_val + "\"");
        }
        break;
    case JsonType::Array:
        if (a.array_val.size() != c.array_val.size()) {
            diffs.push_back(path + ": array size mismatch");
            return;
        }
        for (size_t i = 0; i < a.array_val.size(); ++i) {
            compare_json(a.array_val[i], c.array_val[i], path + "[" + std::to_string(i) + "]", diffs);
        }
        break;
    case JsonType::Object:
        for (const auto &[k, v] : a.object_val) {
            auto it = c.object_val.find(k);
            if (it == c.object_val.end()) {
                diffs.push_back(path + "." + k + ": missing on right");
            } else {
                compare_json(v, it->second, path + "." + k, diffs);
            }
        }
        for (const auto &[k, v] : c.object_val) {
            if (a.object_val.count(k) == 0) {
                diffs.push_back(path + "." + k + ": missing on left");
            }
        }
        break;
    case JsonType::Null:
        break;
    }
}

std::string read_file(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

// default_config.json documents TuningConfig's defaults; it must match TuningConfig{} exactly.
std::vector<std::string> check_default_config() {
    const fs::path path = fs::path(PGAS_SOURCE_DIR) / "configs" / "default_config.json";
    const std::string file_text = read_file(path);
    const std::string default_text = TuningConfig{}.to_json();
    std::vector<std::string> diffs;
    compare_json(JsonParser(file_text, "default_config.json").parse_root(),
                 JsonParser(default_text, "TuningConfig{}").parse_root(), "default_config.json<->TuningConfig{}",
                 diffs);
    // Loading the file must also reproduce the defaults (catches keys the reader ignores).
    const std::string loaded_text = TuningConfig::load_from_json_file(path.string()).to_json();
    compare_json(JsonParser(loaded_text, "loaded").parse_root(), JsonParser(default_text, "TuningConfig{}").parse_root(),
                 "load(default_config.json)<->TuningConfig{}", diffs);
    return diffs;
}

class TreeFuzzer {
public:
    explicit TreeFuzzer(uint64_t seed)
        : rng_(seed) {
    }

    ScheduleTree tree() {
        ScheduleTree t;
        const int n = range(1, 5);
        for (int i = 0; i < n; ++i) {
            t.funcs.push_back(func(i));
        }
        return t;
    }

private:
    std::mt19937_64 rng_;

    int range(int lo, int hi) {
        return std::uniform_int_distribution<int>(lo, hi)(rng_);
    }
    bool coin() {
        return range(0, 1) == 1;
    }
    std::string name() {
        static const char *names[] = {"x", "y", "c", "pg_xo", "pg_xi", "pg_yo", "pg_yi", "r$x", "r$y", "f0", "f1", "__root"};
        return names[range(0, 11)];
    }
    std::string maybe_name() {
        return coin() ? name() : std::string();
    }
    MemoryType mem() {
        static const MemoryType m[] = {MemoryType::Auto, MemoryType::Heap, MemoryType::Stack, MemoryType::Register,
                                       MemoryType::GPUShared, MemoryType::Tile, MemoryType::GPUSharedAsync};
        return m[range(0, 6)];
    }
    TailStrategy tail() {
        static const TailStrategy t[] = {TailStrategy::Auto, TailStrategy::RoundUp, TailStrategy::GuardWithIf,
                                         TailStrategy::ShiftInwards, TailStrategy::PredicateLoads,
                                         TailStrategy::PredicateStores};
        return t[range(0, 5)];
    }
    std::vector<TargetDirective> directives() {
        std::vector<TargetDirective> v(range(0, 2));
        for (TargetDirective &d : v) {
            d.kind = static_cast<TargetDirectiveKind>(range(0, 3));
            d.var_name = name();
            d.int_value = range(0, 64);
        }
        return v;
    }
    std::vector<BoundExtentSpec> bound_extents() {
        std::vector<BoundExtentSpec> v(range(0, 2));
        for (BoundExtentSpec &be : v) {
            be.dim_var = name();
            be.extent = range(1, 512);
        }
        return v;
    }
    StageScheduleSpec stage(int index) {
        StageScheduleSpec s;
        s.stage_index = index;
        for (int i = range(0, 3); i > 0; --i) {
            s.splits.push_back({name(), name(), name(), range(1, 64), tail(), coin()});
        }
        for (int i = range(0, 4); i > 0; --i) {
            s.reorder_vars.push_back(name());
        }
        for (int i = range(0, 1); i > 0; --i) {
            s.fuses.push_back({name(), name(), name()});
        }
        for (int i = range(0, 3); i > 0; --i) {
            s.bindings.push_back({name(), static_cast<LoopAnnotation>(range(0, 6)), coin()});
        }
        for (int i = range(0, 1); i > 0; --i) {
            s.prefetches.push_back({"f" + std::to_string(range(0, 3)), name(), name(), range(1, 4)});
        }
        s.target_directives = directives();
        s.use_atomic = coin();
        s.allow_race_conditions = coin();
        if (coin()) {
            s.rfactor.enabled = true;
            s.rfactor.rvar_name = name();
            s.rfactor.outer_rvar_name = name();
            s.rfactor.inner_rvar_name = name();
            s.rfactor.helper_var_name = name();
            s.rfactor.factor = range(2, 16);
            s.rfactor.vectorize_intermediate = coin();
        }
        return s;
    }
    StagingSpec virtual_node(int depth = 0) {
        StagingSpec v;
        v.kind = static_cast<StagingKind>(range(0, 3));
        for (int i = range(0, 2); i > 0; --i) {
            v.consumer_funcs.push_back("f" + std::to_string(range(0, 3)));
        }
        v.anchor_func = coin() ? "f" + std::to_string(range(0, 3)) : "";
        v.compute_at_var = maybe_name();
        v.store_at_var = maybe_name();
        v.compute_with_peer_func = coin() ? "f" + std::to_string(range(0, 3)) : "";
        v.memory_type = mem();
        v.hoist_storage = coin();
        v.stage_index = range(0, 2);
        v.bx = range(1, 64);
        v.by = range(1, 64);
        v.vec_lanes = range(1, 16);
        v.unroll_outer = range(1, 4);
        v.align_modulus = range(0, 8);
        v.est_bytes = static_cast<uint64_t>(range(0, 1 << 20));
        v.stage_loads_in_registers = coin();
        v.reg_compute_at_var = maybe_name();
        v.reg_vec_lanes = range(1, 8);
        v.reg_unroll_x = range(1, 4);
        v.reg_unroll_y = range(1, 4);
        v.bound_extents = bound_extents();
        if (coin()) {
            v.wrapper_stages.push_back(stage(0));
        }
        if (depth < 2 && coin()) {
            v.nested_stagings.push_back(virtual_node(depth + 1));
        }
        return v;
    }
    GuardAtom guard_atom() {
        GuardAtom g;
        g.kind = static_cast<GuardKind>(range(0, 5));
        if (g.kind == GuardKind::ScalarEq || g.kind == GuardKind::ScalarLe) {
            g.param_name = "p" + std::to_string(range(0, 3));
            g.value = range(-8, 4096);
        } else {
            g.param_name = coin() ? ("p" + std::to_string(range(0, 3))) : "";
            g.dim_index = range(0, 3);
            g.min_val = range(-8, 8);
            g.value = (g.kind == GuardKind::DimModulus) ? range(2, 16) : range(1, 1024);
            g.check_min_modulus = coin();
        }
        return g;
    }
    FuncScheduleSpec func(int index) {
        FuncScheduleSpec f;
        f.func_index = index;
        f.func_name = "f" + std::to_string(index);
        f.placement = static_cast<PlacementKind>(range(0, 3));
        f.compute_at_func = coin() ? "f" + std::to_string(range(0, 3)) : "";
        f.compute_at_var = maybe_name();
        f.store_at_func = coin() ? "f" + std::to_string(range(0, 3)) : "";
        f.store_at_var = maybe_name();
        f.hoist_storage = coin();
        f.async_producer = coin();
        f.never_partition_all = coin();
        f.memory_type = mem();
        for (int i = range(0, 3); i > 0; --i) {
            f.storage_order.push_back(name());
        }
        f.align_dim_var = maybe_name();
        f.align_modulus = range(0, 16);
        f.bound_extents = bound_extents();
        if (coin()) {
            f.fold_storage = StorageFoldSpec{name(), range(2, 64), coin()};
        }
        for (int i = range(0, 2); i > 0; --i) {
            f.stagings.push_back(virtual_node());
        }
        for (int i = range(0, 2); i > 0; --i) {
            StageSpecialization sp;
            sp.stage_index = range(0, 1);
            for (int k = range(1, 3); k > 0; --k) {
                sp.guards.push_back(guard_atom());
            }
            if (coin()) {
                sp.stage_override = stage(sp.stage_index);
            }
            f.stage_specializations.push_back(std::move(sp));
        }
        f.target_directives = directives();
        f.compute_with_func = coin() ? "f" + std::to_string(range(0, 3)) : "";
        f.compute_with_var = maybe_name();
        f.compute_with_align = static_cast<LoopAlignStrategy>(range(0, 3));
        for (int i = range(1, 3), s = 0; s < i; ++s) {
            f.stages.push_back(stage(s));
        }
        f.tile_x = range(1, 64);
        f.tile_y = range(1, 64);
        for (int i = range(0, 3); i > 0; --i) {
            f.tile_extents.push_back(range(1, 128));
        }
        f.unroll_factor = range(1, 8);
        f.est_l1_bytes = static_cast<uint64_t>(range(0, 1 << 16));
        f.est_l2_bytes = static_cast<uint64_t>(range(0, 1 << 20));
        f.est_tlb_pages = static_cast<uint64_t>(range(0, 512));
        f.est_roofline_ns = range(0, 100000) * 0.5;
        return f;
    }
};

std::vector<std::string> check_schedule_tree_round_trip() {
    std::vector<std::string> failures;
    TreeFuzzer fuzz(1337);
    for (int iter = 0; iter < 500; ++iter) {
        const ScheduleTree t = fuzz.tree();
        const std::string json = t.to_json();
        const ScheduleTree parsed = ScheduleTree::parse_json(json);
        if (parsed.structural_hash() != t.structural_hash()) {
            failures.push_back("ScheduleTree JSON round trip changed structural_hash (fuzz iteration " +
                               std::to_string(iter) + ")");
        } else if (parsed.to_json() != json) {
            failures.push_back("ScheduleTree JSON round trip is not idempotent (fuzz iteration " +
                               std::to_string(iter) + ")");
        } else {
            for (size_t i = 0; i < t.funcs.size(); ++i) {
                if (parsed.funcs[i].tile_extents != t.funcs[i].tile_extents) {
                    failures.push_back("ScheduleTree JSON round trip dropped tile_extents (fuzz iteration " +
                                       std::to_string(iter) + ")");
                    break;
                }
            }
        }
        if (failures.size() >= 5) {
            break;
        }
    }
    return failures;
}

std::vector<std::string> check_worker_request_round_trip() {
    std::vector<std::string> failures;

    // Parameter metadata travels as `param.*` records; applying them to fresh Parameters must
    // reproduce the same records.
    ImageParam input(UInt(16), 2, "in\tput");
    input.dim(0).set_bounds(0, 640).set_stride(1);
    input.dim(1).set_estimate(-2, 480);
    input.set_host_alignment(64);
    Param<float> gain("gain", 1.5f, 0.0f, 4.0f);
    gain.set_estimate(2.25f);
    Param<int16_t> offset("offset");
    offset.set(-7);
    Param<bool> flag("flag");
    flag.set(true);
    std::map<std::string, Parameter> params;
    for (const Parameter &p : {input.parameter(), gain.parameter(), offset.parameter(), flag.parameter()}) {
        params.emplace(p.name(), p);
    }
    const std::string records = encode_parameter_records(params);
    std::map<std::string, Parameter> fresh;
    for (const auto &[name, p] : params) {
        fresh.emplace(name, Parameter(p.type(), p.is_buffer(), p.dimensions(), name));
    }
    apply_parameter_records(records, fresh);
    if (encode_parameter_records(fresh) != records) {
        failures.push_back("Worker parameter records do not round trip:\n" + records);
    }

    WorkerRequest req;
    req.target = Target("x86-64-linux-avx2-sse41");
    req.hw = HardwareProfile::parse_json(read_file(fs::path(PGAS_GOLDEN_DIR) / "hw" / "x86_64_linux_avx2.json"));
    req.options.profile_runs = 7;
    req.options.warmup_runs = 0;
    req.options.input_spec = "random:42\nwith\\escapes";
    req.options.seed = 99;
    req.options.memory_limit_bytes = 1ULL << 34;
    req.options.compile_specializations = true;
    req.options.tuning.search.parallel_compile_workers = 3;
    req.collect_profile_counters = true;
    req.isolated_subgraph_id = 2;
    req.candidate = TreeFuzzer(7).tree();
    req.param_records = records;
    const std::string text = encode_worker_request(req);
    const WorkerRequest parsed = parse_worker_request(text);
    if (encode_worker_request(parsed) != text) {
        failures.push_back("WorkerRequest encode/parse round trip is lossy");
    }
    if (parsed.options.sandbox_mode != SandboxMode::InProcess) {
        failures.push_back("Parsed WorkerRequest must run in process");
    }
    return failures;
}

std::vector<std::string> check_worker_protocol_round_trip() {
    std::vector<std::string> failures;

    CandidateRunResult r;
    r.succeeded = true;
    r.timed_out = false;
    r.out_of_memory = true;
    r.budget_skipped = true;
    r.error_message = "line one\nline two with spaces";
    r.wall_time_ns = 12345.5;
    r.profiled_total_ns = 9876.25;
    r.compile_sec = 0.75;
    r.total_samples = 42;
    r.memory_peak_bytes = 1ULL << 33;
    for (const char *fname : {"f0", "out$1"}) {
        FuncProfileMetrics m;
        m.func_name = fname;
        m.time_ns = 101.5;
        m.memory_peak = 7;
        m.stack_peak = 8;
        m.memory_total = 9;
        m.num_allocs = 10;
        m.avg_active_threads = 3.5;
        m.parallel_loops = 11;
        m.parallel_tasks = 12;
        m.points_required_at_root = 13;
        m.points_computed = 14;
        m.scalar_loads = 15;
        m.vector_loads = 16;
        m.gathers = 17;
        m.bytes_loaded = 18;
        m.scalar_stores = 19;
        m.vector_stores = 20;
        m.scatters = 21;
        m.bytes_stored = 22;
        m.realizations = 23;
        m.productions = 24;
        m.points_required_at_realization = 25;
        m.points_required_at_production = 26;
        m.points_required_inwards = 27;
        m.productions_if_inwards = 28;
        m.device_copy_time_ns = 29.5;
        m.device_copy_bytes = 30;
        r.func_metrics[fname] = m;
    }
    const std::string text = r.serialize_text();
    const std::string text2 = CandidateRunResult::deserialize_text(text).serialize_text();
    if (text != text2) {
        failures.push_back("CandidateRunResult serialize_text/deserialize_text round trip is lossy");
    }

    // Frames split at arbitrary byte boundaries must decode back to the original frames.
    const std::vector<WorkerFrame> frames = {
        {"LOAD", 7, "/tmp/p.hlpipe\npgas_worker_request_v1\n"},
        {"EVAL", 1ULL << 40, std::string("bin\0ary\npayload", 15)},
        {"GO", 3, ""},
        {"RESULT", 4, text},
        {"QUIT", 0, ""},
    };
    std::string wire;
    for (const WorkerFrame &f : frames) {
        wire += encode_worker_frame(f.command, f.id, f.payload);
    }
    for (size_t chunk : {size_t{1}, size_t{3}, size_t{64}, wire.size()}) {
        WorkerFrameDecoder dec;
        std::vector<WorkerFrame> got;
        for (size_t pos = 0; pos < wire.size(); pos += chunk) {
            dec.append(wire.data() + pos, std::min(chunk, wire.size() - pos));
            WorkerFrame f;
            while (dec.pop(&f)) {
                got.push_back(f);
            }
        }
        bool ok = got.size() == frames.size();
        for (size_t i = 0; ok && i < frames.size(); ++i) {
            ok = got[i].command == frames[i].command && got[i].id == frames[i].id && got[i].payload == frames[i].payload;
        }
        if (!ok) {
            failures.push_back("WorkerFrameDecoder failed to reassemble frames with chunk size " + std::to_string(chunk));
        }
    }
    return failures;
}

// ---------------------------------------------------------------------------------------------
// Golden-file comparison
// ---------------------------------------------------------------------------------------------

std::vector<std::string> split_lines(const std::string &s) {
    std::vector<std::string> lines;
    std::istringstream in(s);
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    return lines;
}

// Line-based unified diff (LCS) of `expected` vs `actual`, truncated to `max_lines` of output.
std::string unified_diff(const std::string &expected, const std::string &actual, const std::string &label,
                         size_t max_lines = 80) {
    const std::vector<std::string> a = split_lines(expected), bl = split_lines(actual);
    // Trim the common prefix and suffix so the LCS table stays small.
    size_t pre = 0;
    while (pre < a.size() && pre < bl.size() && a[pre] == bl[pre]) {
        ++pre;
    }
    size_t suf = 0;
    while (suf < a.size() - pre && suf < bl.size() - pre && a[a.size() - 1 - suf] == bl[bl.size() - 1 - suf]) {
        ++suf;
    }
    const size_t n = a.size() - pre - suf, m = bl.size() - pre - suf;
    std::vector<std::string> ops;  // " line", "-line", "+line" for the differing middle
    if (n * m <= 16u * 1024u * 1024u) {
        std::vector<std::vector<uint32_t>> lcs(n + 1, std::vector<uint32_t>(m + 1, 0));
        for (size_t i = n; i-- > 0;) {
            for (size_t j = m; j-- > 0;) {
                lcs[i][j] = a[pre + i] == bl[pre + j] ? lcs[i + 1][j + 1] + 1 : std::max(lcs[i + 1][j], lcs[i][j + 1]);
            }
        }
        size_t i = 0, j = 0;
        while (i < n || j < m) {
            if (i < n && j < m && a[pre + i] == bl[pre + j]) {
                ops.push_back(" " + a[pre + i]);
                ++i, ++j;
            } else if (j < m && (i == n || lcs[i][j + 1] >= lcs[i + 1][j])) {
                ops.push_back("+" + bl[pre + j++]);
            } else {
                ops.push_back("-" + a[pre + i++]);
            }
        }
    } else {
        for (size_t i = 0; i < n; ++i) {
            ops.push_back("-" + a[pre + i]);
        }
        for (size_t j = 0; j < m; ++j) {
            ops.push_back("+" + bl[pre + j]);
        }
    }
    std::ostringstream o;
    o << "--- expected/" << label << "\n+++ actual/" << label << "\n";
    o << "@@ -" << pre + 1 << " +" << pre + 1 << " @@\n";
    size_t printed = 0;
    for (size_t k = (pre >= 3 ? pre - 3 : 0); k < pre; ++k) {
        o << " " << a[k] << "\n";
    }
    for (const std::string &op : ops) {
        if (printed++ >= max_lines) {
            o << "... (" << ops.size() - max_lines << " more diff lines)\n";
            break;
        }
        o << op << "\n";
    }
    return o.str();
}

struct GoldenRunner {
    fs::path golden_dir = PGAS_GOLDEN_DIR;
    fs::path actual_dir;
    bool update = false;
    std::string filter;
    std::vector<std::string> failures;
    int checked = 0;
    int written = 0;

    bool selected(const std::string &name) const {
        return filter.empty() || name.find(filter) != std::string::npos;
    }

    void check(const std::string &file_name, const std::string &actual) {
        ++checked;
        const fs::path golden_path = golden_dir / file_name;
        if (update) {
            if (!fs::exists(golden_path) || read_file(golden_path) != actual) {
                std::ofstream(golden_path, std::ios::binary) << actual;
                ++written;
                std::cout << "  updated " << file_name << "\n";
            }
            return;
        }
        if (!fs::exists(golden_path)) {
            failures.push_back(file_name + ": golden file missing (run with PGAS_UPDATE_GOLDEN=1)");
            return;
        }
        const std::string expected = read_file(golden_path);
        if (expected != actual) {
            fs::create_directories(actual_dir);
            std::ofstream(actual_dir / file_name, std::ios::binary) << actual;
            std::ostringstream msg;
            msg << file_name << ": snapshot mismatch (full actual output: " << (actual_dir / file_name).string()
                << ")\n"
                << unified_diff(expected, actual, file_name);
            failures.push_back(msg.str());
        }
    }
};

HardwareProfile load_hardware(const GoldenTarget &gt, GoldenRunner &runner) {
    const fs::path path = gt.in_targets_dir ? fs::path(PGAS_SOURCE_DIR) / "targets" / gt.hw_profile :
                                              runner.golden_dir / "hw" / gt.hw_profile;
    if (!fs::exists(path)) {
        if (!runner.update || gt.in_targets_dir) {
            throw std::runtime_error("missing hardware profile " + path.string() +
                                     (gt.in_targets_dir ? "" : " (run with PGAS_UPDATE_GOLDEN=1 to generate it once)"));
        }
        // Generated once from target-derived defaults (never host probes), then checked in and
        // kept fixed even if the probe defaults change later.
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary)
            << HardwareProfile::probe_for_target(Target(gt.target), /*allow_host_probe=*/false).to_json();
        std::cout << "  generated hardware profile " << path.string() << "\n";
    }
    return HardwareProfile::load_from_json_file(path.string());
}

// Child-process mode: snapshot one fixture for every target into `out_dir`. Each fixture runs in
// a fresh process and is built exactly once, because Halide's global `unique_name` counters would
// otherwise append order-dependent `$N` suffixes to the explicit Func names.
int run_fixture_child(const std::string &fixture_name, const fs::path &out_dir, const std::vector<HardwareProfile> &hws) {
    const auto &fixtures = pgas_golden::all_fixtures();
    auto it = std::find_if(fixtures.begin(), fixtures.end(), [&](const Fixture &f) { return f.name == fixture_name; });
    if (it == fixtures.end()) {
        std::cerr << "unknown fixture " << fixture_name << "\n";
        return 2;
    }
    Pipeline pipeline = it->build();
    const auto &targets = pgas_golden::all_targets();
    for (size_t t = 0; t < targets.size(); ++t) {
        std::string snapshot;
        try {
            snapshot = snapshot_case(*it, pipeline, targets[t], hws[t]);
        } catch (const Halide::Error &e) {
            snapshot = std::string("# EXCEPTION: ") + e.what() + "\n";
        } catch (const std::exception &e) {
            snapshot = std::string("# EXCEPTION: ") + e.what() + "\n";
        }
        std::ofstream(out_dir / (it->name + "__" + targets[t].tag + ".txt"), std::ios::binary) << snapshot;
    }
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    GoldenRunner runner;
    runner.actual_dir = fs::current_path() / "pgas_golden_actual";
    if (const std::string u = Halide::Internal::get_env_variable("PGAS_UPDATE_GOLDEN"); !u.empty()) {
        runner.update = (u == "1");
    }
    if (const std::string f = Halide::Internal::get_env_variable("PGAS_GOLDEN_FILTER"); !f.empty()) {
        runner.filter = f;
    }
    const auto t_start = std::chrono::steady_clock::now();

    std::vector<HardwareProfile> hws;
    for (const GoldenTarget &gt : pgas_golden::all_targets()) {
        try {
            hws.push_back(load_hardware(gt, runner));
        } catch (const std::exception &e) {
            std::cerr << "hardware profile: " << e.what() << "\n";
            return 1;
        }
    }

    if (argc == 4 && std::string(argv[1]) == "--fixture") {
        return run_fixture_child(argv[2], argv[3], hws);
    }

    // 1. Invariants.
    auto run_invariant = [&](const char *label, const std::function<std::vector<std::string>()> &check) {
        try {
            for (const std::string &f : check()) {
                runner.failures.push_back(std::string(label) + ": " + f);
            }
        } catch (const std::exception &e) {
            runner.failures.push_back(std::string(label) + ": exception: " + e.what());
        } catch (const Halide::Error &e) {
            runner.failures.push_back(std::string(label) + ": exception: " + e.what());
        }
    };
    run_invariant("default_config", check_default_config);
    run_invariant("schedule_tree_round_trip", check_schedule_tree_round_trip);
    run_invariant("worker_protocol_round_trip", check_worker_protocol_round_trip);
    run_invariant("worker_request_round_trip", check_worker_request_round_trip);

    // 2. Per-target HardwareModel dumps.
    const auto &targets = pgas_golden::all_targets();
    for (size_t t = 0; t < targets.size(); ++t) {
        const std::string hm_name = "hw_model__" + targets[t].tag + ".txt";
        if (runner.selected(hm_name)) {
            runner.check(hm_name, dump_hardware_model(targets[t], HardwareModel::from_profile(Target(targets[t].target), hws[t])));
        }
    }

    // 3. Per-(fixture, target) snapshots, one child process per fixture, all in parallel.
    const fs::path scratch = fs::temp_directory_path() / ("pgas_golden_" + std::to_string(pgas_test::current_process_id()));
    fs::create_directories(scratch);
    std::vector<std::pair<const Fixture *, pgas_test::ChildProcess>> children;
    for (const Fixture &fx : pgas_golden::all_fixtures()) {
        bool any = false;
        for (const GoldenTarget &gt : targets) {
            any = any || runner.selected(fx.name + "__" + gt.tag + ".txt");
        }
        if (any) {
            children.emplace_back(&fx, pgas_test::spawn_child({argv[0], "--fixture", fx.name, scratch.string()}));
        }
    }
    for (const auto &[fx, child] : children) {
        int status = 0;
        if (!pgas_test::wait_child(child, &status)) {
            runner.failures.push_back(fx->name + ": snapshot child process failed (status " + std::to_string(status) + ")");
            continue;
        }
        for (const GoldenTarget &gt : targets) {
            const std::string name = fx->name + "__" + gt.tag + ".txt";
            if (runner.selected(name)) {
                runner.check(name, read_file(scratch / name));
            }
        }
    }
    fs::remove_all(scratch);

    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    std::cout << "Checked " << runner.checked << " snapshots in " << fmt_double(sec, "%.1f") << " s";
    if (runner.update) {
        std::cout << ", rewrote " << runner.written;
    }
    std::cout << "\n";
    if (!runner.failures.empty()) {
        std::cerr << runner.failures.size() << " golden failure(s):\n";
        for (const std::string &f : runner.failures) {
            std::cerr << "\n"
                      << f << "\n";
        }
        std::cerr << "\nIf the change is intended, rerun with PGAS_UPDATE_GOLDEN=1 and review the diff.\n";
        return 1;
    }
    std::cout << "Success!\n";
    return 0;
}
