#include "ScheduleTree.h"

#include "DAGAnalyzer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Halide {
namespace Internal {
namespace Autoscheduler {
namespace PGAS {

namespace {

struct Fnv1a64 {
    uint64_t state = 14695981039346656037ULL;

    void mix_byte(uint8_t b) {
        state ^= static_cast<uint64_t>(b);
        state *= 1099511628211ULL;
    }

    void mix_u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            mix_byte(static_cast<uint8_t>((v >> (i * 8)) & 0xffU));
        }
    }

    void mix_i32(int32_t v) {
        uint32_t u = static_cast<uint32_t>(v);
        for (int i = 0; i < 4; ++i) {
            mix_byte(static_cast<uint8_t>((u >> (i * 8)) & 0xffU));
        }
    }

    void mix_bool(bool v) {
        mix_byte(v ? 1U : 0U);
    }

    void mix_str(const std::string &s) {
        mix_u64(static_cast<uint64_t>(s.size()));
        for (char c : s) {
            mix_byte(static_cast<uint8_t>(static_cast<unsigned char>(c)));
        }
    }
};

std::string short_dim_name(const std::string &qualified_dim) {
    size_t dot = qualified_dim.rfind('.');
    if (dot == std::string::npos) {
        return qualified_dim;
    }
    return qualified_dim.substr(dot + 1);
}

bool dim_name_matches(const std::string &dim_var, const std::string &name) {
    if (dim_var == name) {
        return true;
    }
    if (dim_var.size() > name.size() &&
        dim_var[dim_var.size() - name.size() - 1] == '.' &&
        dim_var.compare(dim_var.size() - name.size(), name.size(), name) == 0) {
        return true;
    }
    return false;
}

const Dim *find_dims_entry(const std::vector<Dim> &dims, const std::string &var_name) {
    for (const auto &d : dims) {
        if (dim_name_matches(d.var, var_name)) {
            return &d;
        }
    }
    return nullptr;
}

const Dim *find_stage_dim(const Stage &stage, const std::string &var_name) {
    return find_dims_entry(stage.get_schedule().dims(), var_name);
}

bool has_storage_dim(const Func &f, const std::string &var_name) {
    const auto &sdims = f.function().schedule().storage_dims();
    for (const auto &sd : sdims) {
        if (dim_name_matches(sd.var, var_name)) {
            return true;
        }
    }
    return false;
}

VarOrRVar make_stage_var_or_rvar(const Stage &stage, const std::string &var_name, bool fallback_is_rvar) {
    if (var_name == "__outermost") {
        return VarOrRVar(Var::outermost());
    }
    if (const Dim *d = find_stage_dim(stage, var_name)) {
        return d->is_rvar() ? VarOrRVar(RVar(var_name)) : VarOrRVar(Var(var_name));
    }
    return fallback_is_rvar ? VarOrRVar(RVar(var_name)) : VarOrRVar(Var(var_name));
}

bool is_rvar_on_consumer(const Func &cons, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost" || var_name == "__root") {
        return false;
    }
    if (!cons.is_extern() && cons.function().has_pure_definition()) {
        if (const Dim *d = find_dims_entry(cons.function().definition().schedule().dims(), var_name)) {
            return d->is_rvar();
        }
    }
    for (const auto &upd : cons.function().updates()) {
        if (const Dim *d = find_dims_entry(upd.schedule().dims(), var_name)) {
            return d->is_rvar();
        }
    }
    return false;
}

void apply_compute_at_target(Func &f, const Func &cons, const std::string &var_name) {
    if (var_name.empty() || var_name == "__outermost") {
        f.compute_at(cons, Var::outermost());
    } else if (is_rvar_on_consumer(cons, var_name)) {
        f.compute_at(cons, RVar(var_name));
    } else {
        f.compute_at(cons, Var(var_name));
    }
}

void apply_store_at_target(Func &f, const Func &cons, const std::string &var_name) {
    if (var_name == "__root") {
        f.store_root();
    } else if (var_name.empty() || var_name == "__outermost") {
        f.store_at(cons, Var::outermost());
    } else if (is_rvar_on_consumer(cons, var_name)) {
        f.store_at(cons, RVar(var_name));
    } else {
        f.store_at(cons, Var(var_name));
    }
}

void apply_hoist_storage_target(Func &f, const Func &cons, const std::string &var_name) {
    if (var_name == "__root") {
        f.hoist_storage_root();
    } else if (var_name.empty() || var_name == "__outermost") {
        f.hoist_storage(cons, Var::outermost());
    } else if (is_rvar_on_consumer(cons, var_name)) {
        f.hoist_storage(cons, RVar(var_name));
    } else {
        f.hoist_storage(cons, Var(var_name));
    }
}

// Walks outward from `anchor_var` in `cons`'s loop nest, stopping at (not past)
// the first enclosing parallel/vectorized/GPU loop so allocation hoisting never
// introduces a cross-thread data race.
std::string resolve_legal_hoist_var(const Func &cons, const std::string &anchor_var) {
    if (anchor_var.empty() || anchor_var == "__outermost" || anchor_var == "__root") {
        return anchor_var;
    }

    auto collect_chain_for_dims = [&](const std::vector<Dim> &dims, std::vector<std::string> *out_chain) -> bool {
        size_t pos = dims.size();
        for (size_t i = 0; i < dims.size(); ++i) {
            if (dim_name_matches(dims[i].var, anchor_var)) {
                pos = i;
                break;
            }
        }
        if (pos == dims.size()) {
            return false;
        }
        out_chain->clear();
        for (size_t p = pos; p < dims.size(); ++p) {
            out_chain->push_back(short_dim_name(dims[p].var));
            if (dims[p].is_parallel()) {
                break;
            }
        }
        return true;
    };

    std::vector<std::vector<std::string>> chains;
    if (!cons.is_extern() && cons.function().has_pure_definition()) {
        std::vector<std::string> ch;
        if (collect_chain_for_dims(cons.function().definition().schedule().dims(), &ch)) {
            chains.push_back(std::move(ch));
        }
    }
    for (const auto &upd : cons.function().updates()) {
        std::vector<std::string> ch;
        if (collect_chain_for_dims(upd.schedule().dims(), &ch)) {
            chains.push_back(std::move(ch));
        }
    }

    if (chains.empty()) {
        return anchor_var;
    }

    const auto &primary = chains.front();
    for (size_t idx = primary.size(); idx > 0; --idx) {
        const std::string &cand = primary[idx - 1];
        bool in_all = true;
        for (size_t k = 1; k < chains.size(); ++k) {
            if (std::find(chains[k].begin(), chains[k].end(), cand) == chains[k].end()) {
                in_all = false;
                break;
            }
        }
        if (in_all) {
            return cand;
        }
    }
    return anchor_var;
}

TailStrategy sanitize_tail_strategy(TailStrategy tail, bool is_rvar, int stage_index) {
    if (is_rvar) {
        if (tail != TailStrategy::GuardWithIf && tail != TailStrategy::Auto) {
            return TailStrategy::GuardWithIf;
        }
        return tail;
    }
    if (stage_index >= 1 && tail == TailStrategy::ShiftInwards) {
        return TailStrategy::GuardWithIf;
    }
    return tail;
}

// Determines whether `reorder_vars` was authored against pre-fuse loop names
// (e.g. `reorder(xi, yi, xo, yo)` followed by `fuse(xo, yo, tile_xy)`) rather
// than post-fuse loop names (`fuse` first, then `reorder(xi, yi, tile_xy)`).
bool should_reorder_before_fuse(const Stage &stage, const StageScheduleSpec &st) {
    if (st.fuses.empty() || st.reorder_vars.size() < 2) {
        return false;
    }
    for (const auto &rv : st.reorder_vars) {
        if (rv != "__outermost" && find_stage_dim(stage, rv) == nullptr) {
            for (const auto &fu : st.fuses) {
                if (fu.fused_var == rv) {
                    return false;
                }
            }
        }
    }
    for (const auto &fu : st.fuses) {
        for (const auto &rv : st.reorder_vars) {
            if ((fu.var1 != fu.fused_var && rv == fu.var1) ||
                (fu.var2 != fu.fused_var && rv == fu.var2)) {
                return true;
            }
        }
    }
    return false;
}

std::optional<int64_t> constant_rvar_extent(const Stage &stage, const std::string &rvar_name) {
    for (const auto &rv : stage.get_schedule().rvars()) {
        if (dim_name_matches(rv.var, rvar_name)) {
            return as_const_int(simplify(rv.extent));
        }
    }
    return std::nullopt;
}

const char *placement_to_str(PlacementKind p) {
    switch (p) {
    case PlacementKind::ComputeInline:
        return "ComputeInline";
    case PlacementKind::ComputeRoot:
        return "ComputeRoot";
    case PlacementKind::ComputeAt:
        return "ComputeAt";
    case PlacementKind::StoreAtComputeAt:
        return "StoreAtComputeAt";
    }
    return "ComputeRoot";
}

PlacementKind placement_from_str(const std::string &s) {
    if (s == "ComputeInline" || s == "0") {
        return PlacementKind::ComputeInline;
    }
    if (s == "ComputeRoot" || s == "1") {
        return PlacementKind::ComputeRoot;
    }
    if (s == "ComputeAt" || s == "2") {
        return PlacementKind::ComputeAt;
    }
    if (s == "StoreAtComputeAt" || s == "3") {
        return PlacementKind::StoreAtComputeAt;
    }
    user_error << "ProfileGuided: invalid PlacementKind '" << s << "'\n";
    return PlacementKind::ComputeRoot;
}

const char *annotation_to_str(LoopAnnotation a) {
    switch (a) {
    case LoopAnnotation::Serial:
        return "Serial";
    case LoopAnnotation::Vectorize:
        return "Vectorize";
    case LoopAnnotation::Parallel:
        return "Parallel";
    case LoopAnnotation::Unroll:
        return "Unroll";
    case LoopAnnotation::GPUBlock:
        return "GPUBlock";
    case LoopAnnotation::GPUThread:
        return "GPUThread";
    case LoopAnnotation::GPULane:
        return "GPULane";
    }
    return "Serial";
}

LoopAnnotation annotation_from_str(const std::string &s) {
    if (s == "Serial" || s == "0") {
        return LoopAnnotation::Serial;
    }
    if (s == "Vectorize" || s == "1") {
        return LoopAnnotation::Vectorize;
    }
    if (s == "Parallel" || s == "2") {
        return LoopAnnotation::Parallel;
    }
    if (s == "Unroll" || s == "3") {
        return LoopAnnotation::Unroll;
    }
    if (s == "GPUBlock" || s == "4") {
        return LoopAnnotation::GPUBlock;
    }
    if (s == "GPUThread" || s == "5") {
        return LoopAnnotation::GPUThread;
    }
    if (s == "GPULane" || s == "6") {
        return LoopAnnotation::GPULane;
    }
    user_error << "ProfileGuided: invalid LoopAnnotation '" << s << "'\n";
    return LoopAnnotation::Serial;
}

const char *tail_to_str(TailStrategy t) {
    switch (t) {
    case TailStrategy::RoundUp:
        return "RoundUp";
    case TailStrategy::GuardWithIf:
        return "GuardWithIf";
    case TailStrategy::PredicateLoads:
        return "PredicateLoads";
    case TailStrategy::PredicateStores:
        return "PredicateStores";
    case TailStrategy::ShiftInwards:
        return "ShiftInwards";
    case TailStrategy::ShiftInwardsAndBlend:
        return "ShiftInwardsAndBlend";
    case TailStrategy::RoundUpAndBlend:
        return "RoundUpAndBlend";
    case TailStrategy::Auto:
        return "Auto";
    }
    return "Auto";
}

TailStrategy tail_from_str(const std::string &s) {
    if (s == "RoundUp") {
        return TailStrategy::RoundUp;
    }
    if (s == "GuardWithIf" || s == "Predicate") {
        return TailStrategy::GuardWithIf;
    }
    if (s == "PredicateLoads") {
        return TailStrategy::PredicateLoads;
    }
    if (s == "PredicateStores") {
        return TailStrategy::PredicateStores;
    }
    if (s == "ShiftInwards") {
        return TailStrategy::ShiftInwards;
    }
    if (s == "ShiftInwardsAndBlend") {
        return TailStrategy::ShiftInwardsAndBlend;
    }
    if (s == "RoundUpAndBlend") {
        return TailStrategy::RoundUpAndBlend;
    }
    if (s == "Auto") {
        return TailStrategy::Auto;
    }
    user_error << "ProfileGuided: invalid TailStrategy '" << s << "'\n";
    return TailStrategy::Auto;
}

const char *memory_type_to_str(MemoryType m) {
    switch (m) {
    case MemoryType::Auto:
        return "Auto";
    case MemoryType::Heap:
        return "Heap";
    case MemoryType::Stack:
        return "Stack";
    case MemoryType::Register:
        return "Register";
    case MemoryType::GPUShared:
        return "GPUShared";
    case MemoryType::GPUTexture:
        return "GPUTexture";
    case MemoryType::LockedCache:
        return "LockedCache";
    case MemoryType::VTCM:
        return "VTCM";
    case MemoryType::Tile:
        return "Tile";
    case MemoryType::GPUSharedAsync:
        return "GPUSharedAsync";
    }
    return "Auto";
}

MemoryType memory_type_from_str(const std::string &s) {
    if (s == "Auto") {
        return MemoryType::Auto;
    }
    if (s == "Heap") {
        return MemoryType::Heap;
    }
    if (s == "Stack") {
        return MemoryType::Stack;
    }
    if (s == "Register") {
        return MemoryType::Register;
    }
    if (s == "GPUShared") {
        return MemoryType::GPUShared;
    }
    if (s == "GPUTexture") {
        return MemoryType::GPUTexture;
    }
    if (s == "LockedCache") {
        return MemoryType::LockedCache;
    }
    if (s == "VTCM") {
        return MemoryType::VTCM;
    }
    if (s == "Tile" || s == "AMXTile") {
        return MemoryType::Tile;
    }
    if (s == "GPUSharedAsync") {
        return MemoryType::GPUSharedAsync;
    }
    user_error << "ProfileGuided: invalid MemoryType '" << s << "'\n";
    return MemoryType::Auto;
}

const char *align_strategy_to_str(LoopAlignStrategy a) {
    switch (a) {
    case LoopAlignStrategy::AlignStart:
        return "AlignStart";
    case LoopAlignStrategy::AlignEnd:
        return "AlignEnd";
    case LoopAlignStrategy::NoAlign:
        return "NoAlign";
    case LoopAlignStrategy::Auto:
        return "Auto";
    }
    return "Auto";
}

LoopAlignStrategy align_strategy_from_str(const std::string &s) {
    if (s == "AlignStart") {
        return LoopAlignStrategy::AlignStart;
    }
    if (s == "AlignEnd") {
        return LoopAlignStrategy::AlignEnd;
    }
    if (s == "NoAlign") {
        return LoopAlignStrategy::NoAlign;
    }
    if (s == "Auto") {
        return LoopAlignStrategy::Auto;
    }
    user_error << "ProfileGuided: invalid LoopAlignStrategy '" << s << "'\n";
    return LoopAlignStrategy::Auto;
}

void write_quoted(std::ostream &os, const std::string &s) {
    os << '"';
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (ch) {
        case '\\':
            os << "\\\\";
            break;
        case '"':
            os << "\\\"";
            break;
        case '\n':
            os << "\\n";
            break;
        case '\r':
            os << "\\r";
            break;
        case '\t':
            os << "\\t";
            break;
        default:
            if (c < 0x20U || c == 0x7fU) {
                static constexpr char hex[] = "0123456789abcdef";
                os << "\\x" << hex[(c >> 4) & 0xfU] << hex[c & 0xfU];
            } else {
                os << ch;
            }
            break;
        }
    }
    os << '"';
}

class TextTokenizer {
    const std::string &src;
    size_t pos = 0;

    void skip_ws_and_comments() {
        while (pos < src.size()) {
            const unsigned char c = static_cast<unsigned char>(src[pos]);
            if (std::isspace(c)) {
                ++pos;
            } else if (src[pos] == '#') {
                while (pos < src.size() && src[pos] != '\n') {
                    ++pos;
                }
            } else {
                break;
            }
        }
    }

    static int hex_val(char ch) {
        if (ch >= '0' && ch <= '9') {
            return ch - '0';
        }
        if (ch >= 'a' && ch <= 'f') {
            return 10 + (ch - 'a');
        }
        if (ch >= 'A' && ch <= 'F') {
            return 10 + (ch - 'A');
        }
        return -1;
    }

public:
    explicit TextTokenizer(const std::string &s)
        : src(s) {
    }

    std::string read_word() {
        skip_ws_and_comments();
        user_assert(pos < src.size() && src[pos] != '"')
            << "ProfileGuided: unexpected end or quoted string in serialized ScheduleTree at offset " << pos << "\n";
        const size_t start = pos;
        while (pos < src.size() &&
               !std::isspace(static_cast<unsigned char>(src[pos])) &&
               src[pos] != '"' && src[pos] != '#') {
            ++pos;
        }
        return src.substr(start, pos - start);
    }

    void expect(const char *kw) {
        const std::string got = read_word();
        user_assert(got == kw)
            << "ProfileGuided: expected '" << kw << "', got '" << got << "' in serialized ScheduleTree\n";
    }

    std::string read_quoted() {
        skip_ws_and_comments();
        user_assert(pos < src.size() && src[pos] == '"')
            << "ProfileGuided: expected quoted string in serialized ScheduleTree at offset " << pos << "\n";
        ++pos;  // consume opening quote
        std::string out;
        while (pos < src.size()) {
            char ch = src[pos++];
            if (ch == '"') {
                return out;
            }
            if (ch == '\\') {
                user_assert(pos < src.size()) << "ProfileGuided: unterminated escape in ScheduleTree string\n";
                char esc = src[pos++];
                switch (esc) {
                case '\\':
                    out.push_back('\\');
                    break;
                case '"':
                    out.push_back('"');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'x': {
                    user_assert(pos + 1 < src.size()) << "ProfileGuided: truncated hex escape in ScheduleTree string\n";
                    int hi = hex_val(src[pos]);
                    int lo = hex_val(src[pos + 1]);
                    user_assert(hi >= 0 && lo >= 0) << "ProfileGuided: invalid hex escape in ScheduleTree string\n";
                    pos += 2;
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    break;
                }
                default:
                    out.push_back(esc);
                    break;
                }
            } else {
                out.push_back(ch);
            }
        }
        user_error << "ProfileGuided: unterminated quoted string in serialized ScheduleTree\n";
        return out;
    }

    int read_int() {
        const std::string w = read_word();
        std::istringstream iss(w);
        iss.imbue(std::locale::classic());
        int v = 0;
        iss >> v;
        user_assert(!iss.fail() && iss.eof())
            << "ProfileGuided: invalid integer '" << w << "' in serialized ScheduleTree\n";
        return v;
    }

    size_t read_size() {
        const uint64_t v = read_u64();
        user_assert(v <= static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
            << "ProfileGuided: size overflow in serialized ScheduleTree\n";
        return static_cast<size_t>(v);
    }

    uint64_t read_u64() {
        const std::string w = read_word();
        user_assert(!w.empty() && w[0] != '-')
            << "ProfileGuided: invalid uint64 '" << w << "' in serialized ScheduleTree\n";
        std::istringstream iss(w);
        iss.imbue(std::locale::classic());
        uint64_t v = 0;
        iss >> v;
        user_assert(!iss.fail() && iss.eof())
            << "ProfileGuided: invalid uint64 '" << w << "' in serialized ScheduleTree\n";
        return v;
    }

    bool read_bool() {
        const std::string w = read_word();
        if (w == "1" || w == "true") {
            return true;
        }
        if (w == "0" || w == "false") {
            return false;
        }
        user_error << "ProfileGuided: invalid boolean '" << w << "' in serialized ScheduleTree\n";
        return false;
    }

    double read_double() {
        const std::string w = read_word();
        if (w == "nan") {
            return std::numeric_limits<double>::quiet_NaN();
        }
        if (w == "inf") {
            return std::numeric_limits<double>::infinity();
        }
        if (w == "-inf") {
            return -std::numeric_limits<double>::infinity();
        }
        std::istringstream iss(w);
        iss.imbue(std::locale::classic());
        double v = 0.0;
        iss >> v;
        user_assert(!iss.fail() && iss.eof())
            << "ProfileGuided: invalid double '" << w << "' in serialized ScheduleTree\n";
        return v;
    }
};

}  // namespace

const FuncScheduleSpec *ScheduleTree::find_func(const std::string &name) const {
    for (const auto &f : funcs) {
        if (f.func_name == name) {
            return &f;
        }
    }
    return nullptr;
}

FuncScheduleSpec *ScheduleTree::find_func(const std::string &name) {
    for (auto &f : funcs) {
        if (f.func_name == name) {
            return &f;
        }
    }
    return nullptr;
}

uint64_t ScheduleTree::structural_hash() const {
    Fnv1a64 h;

    std::vector<size_t> order(funcs.size());
    for (size_t i = 0; i < funcs.size(); ++i) {
        order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (funcs[a].func_index != funcs[b].func_index) {
            return funcs[a].func_index < funcs[b].func_index;
        }
        return funcs[a].func_name < funcs[b].func_name;
    });

    h.mix_u64(static_cast<uint64_t>(order.size()));
    for (size_t idx : order) {
        const FuncScheduleSpec &f = funcs[idx];
        h.mix_i32(f.func_index);
        h.mix_str(f.func_name);
        h.mix_i32(static_cast<int32_t>(f.placement));
        h.mix_str(f.compute_at_func);
        h.mix_str(f.compute_at_var);
        h.mix_str(f.store_at_func);
        h.mix_str(f.store_at_var);
        h.mix_bool(f.hoist_storage);
        h.mix_bool(f.never_partition_all);
        h.mix_i32(static_cast<int32_t>(f.memory_type));

        h.mix_u64(static_cast<uint64_t>(f.storage_order.size()));
        for (const auto &dim : f.storage_order) {
            h.mix_str(dim);
        }

        h.mix_str(f.align_dim_var);
        h.mix_i32(f.align_modulus);

        h.mix_bool(f.fold_storage.has_value());
        if (f.fold_storage.has_value()) {
            h.mix_str(f.fold_storage->dim_var);
            h.mix_i32(f.fold_storage->factor);
            h.mix_bool(f.fold_storage->fold_forward);
        }

        h.mix_str(f.compute_with_func);
        h.mix_str(f.compute_with_var);
        h.mix_i32(static_cast<int32_t>(f.compute_with_align));

        h.mix_u64(static_cast<uint64_t>(f.stages.size()));
        for (const auto &st : f.stages) {
            h.mix_i32(st.stage_index);

            h.mix_u64(static_cast<uint64_t>(st.splits.size()));
            for (const auto &sp : st.splits) {
                h.mix_str(sp.old_var);
                h.mix_str(sp.outer_var);
                h.mix_str(sp.inner_var);
                h.mix_i32(sp.factor);
                h.mix_i32(static_cast<int32_t>(sp.tail));
                h.mix_bool(sp.is_rvar);
            }

            h.mix_u64(static_cast<uint64_t>(st.reorder_vars.size()));
            for (const auto &rv : st.reorder_vars) {
                h.mix_str(rv);
            }

            h.mix_u64(static_cast<uint64_t>(st.fuses.size()));
            for (const auto &fu : st.fuses) {
                h.mix_str(fu.var1);
                h.mix_str(fu.var2);
                h.mix_str(fu.fused_var);
            }

            h.mix_u64(static_cast<uint64_t>(st.bindings.size()));
            for (const auto &b : st.bindings) {
                h.mix_str(b.var);
                h.mix_i32(static_cast<int32_t>(b.annotation));
                h.mix_bool(b.is_rvar);
            }

            h.mix_bool(st.use_atomic);
            h.mix_bool(st.allow_race_conditions);

            h.mix_bool(st.rfactor.enabled);
            if (st.rfactor.enabled) {
                h.mix_str(st.rfactor.rvar_name);
                h.mix_str(st.rfactor.outer_rvar_name);
                h.mix_str(st.rfactor.inner_rvar_name);
                h.mix_str(st.rfactor.helper_var_name);
                h.mix_i32(st.rfactor.factor);
                h.mix_bool(st.rfactor.vectorize_intermediate);
            }
        }
    }

    return h.state;
}

void ScheduleTree::apply_to_pipeline(Pipeline &pipeline, const Target &target) const {
    if (funcs.empty() || !pipeline.defined()) {
        return;
    }

    std::set<std::string> output_names;
    for (const Func &out_f : pipeline.outputs()) {
        output_names.insert(out_f.name());
    }

    // Fetch all Func handles up front before any rfactor() call alters the
    // Pipeline's topological function count.
    std::vector<Func> idx_to_func;
    idx_to_func.reserve(funcs.size());
    std::map<std::string, Func> name_to_func;
    for (const auto &spec : funcs) {
        Func fh = pipeline.get_func(static_cast<size_t>(spec.func_index));
        idx_to_func.push_back(fh);
        if (!spec.func_name.empty()) {
            name_to_func.emplace(spec.func_name, fh);
        }
        name_to_func.emplace(fh.name(), fh);
    }

    // Reverse topological order: consumers (outputs) first, producers second.
    std::vector<size_t> rev_order(funcs.size());
    for (size_t i = 0; i < funcs.size(); ++i) {
        rev_order[i] = i;
    }
    std::stable_sort(rev_order.begin(), rev_order.end(), [&](size_t a, size_t b) {
        return funcs[a].func_index > funcs[b].func_index;
    });

    // Pass 1: Storage layout, rfactor, loop reshaping (splits, fuses, reorders),
    // and loop bindings on all non-inlined Funcs.
    for (size_t idx : rev_order) {
        const FuncScheduleSpec &spec = funcs[idx];
        Func &f = idx_to_func[idx];
        const bool is_output = output_names.count(f.name()) > 0;

        if (spec.placement == PlacementKind::ComputeInline && !is_output) {
            continue;
        }

        // Storage layout directives (Func-level).
        if (spec.storage_order.size() >= 2) {
            std::vector<Var> storage_vars;
            std::set<std::string> seen;
            for (const auto &vname : spec.storage_order) {
                if (!vname.empty() && !seen.count(vname) && has_storage_dim(f, vname)) {
                    seen.insert(vname);
                    storage_vars.emplace_back(vname);
                }
            }
            if (storage_vars.size() >= 2) {
                f.reorder_storage(storage_vars);
            }
        }

        if (!is_output) {
            if (spec.memory_type != MemoryType::Auto) {
                f.store_in(spec.memory_type);
            }
            if (!spec.align_dim_var.empty() && spec.align_modulus > 0 && has_storage_dim(f, spec.align_dim_var)) {
                f.align_storage(Var(spec.align_dim_var), spec.align_modulus);
            }
            if (spec.fold_storage.has_value() &&
                !spec.fold_storage->dim_var.empty() &&
                spec.fold_storage->factor > 0 &&
                has_storage_dim(f, spec.fold_storage->dim_var)) {
                f.fold_storage(Var(spec.fold_storage->dim_var),
                               spec.fold_storage->factor,
                               spec.fold_storage->fold_forward);
            }
        }

        if (f.function().has_extern_definition()) {
            continue;
        }

        for (const auto &st : spec.stages) {
            if (st.stage_index < 0) {
                continue;
            }
            if (st.stage_index == 0 && !f.function().has_pure_definition()) {
                continue;
            }
            if (st.stage_index >= 1 && st.stage_index - 1 >= f.num_update_definitions()) {
                continue;
            }

            Stage stage = (st.stage_index == 0) ? Stage(f) : f.update(st.stage_index - 1);

            // associative RDom rfactor on update stages.
            if (st.rfactor.enabled && st.stage_index >= 1) {
                const auto &rf = st.rfactor;
                const Dim *rdim = rf.rvar_name.empty() ? nullptr : find_stage_dim(stage, rf.rvar_name);
                if (rdim && rdim->is_rvar() &&
                    !rf.outer_rvar_name.empty() &&
                    !rf.inner_rvar_name.empty() &&
                    rf.outer_rvar_name != rf.inner_rvar_name &&
                    !rf.helper_var_name.empty() &&
                    rf.factor > 0) {
                    const std::optional<int64_t> orig_ext = constant_rvar_extent(stage, rf.rvar_name);
                    stage.split(RVar(rf.rvar_name),
                                RVar(rf.outer_rvar_name),
                                RVar(rf.inner_rvar_name),
                                rf.factor,
                                TailStrategy::GuardWithIf);
                    Func inter = f.update(st.stage_index - 1).rfactor(RVar(rf.outer_rvar_name), Var(rf.helper_var_name));
                    stage = f.update(st.stage_index - 1);

                    if (spec.placement == PlacementKind::ComputeRoot || is_output) {
                        inter.compute_root();
                    } else {
                        inter.compute_at(f, Var::outermost());
                    }

                    if (rf.vectorize_intermediate) {
                        const Type elem_t = f.types().empty() ? Float(32) : f.types()[0];
                        const int vec_w = std::max(2, target.natural_vector_size(elem_t));
                        if (orig_ext.has_value() && *orig_ext > 0) {
                            const int64_t outer_ext = (*orig_ext + rf.factor - 1) / rf.factor;
                            if (outer_ext >= 2 && outer_ext <= 16) {
                                inter.vectorize(Var(rf.helper_var_name));
                                inter.update(0).vectorize(Var(rf.helper_var_name));
                            } else if (outer_ext > 16) {
                                inter.vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
                                inter.update(0).vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
                            }
                        } else {
                            inter.vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
                            inter.update(0).vectorize(Var(rf.helper_var_name), vec_w, TailStrategy::GuardWithIf);
                        }
                    } else if ((spec.placement == PlacementKind::ComputeRoot || is_output) && !target.has_gpu_feature()) {
                        // Pad intermediate slices to 64B cache lines and parallelize across synthesized `u`.
                        const Type elem_t = f.types().empty() ? Float(32) : f.types()[0];
                        const int cl_elems = std::max(2, 64 / std::max(1, elem_t.bytes()));
                        if (inter.args().size() >= 2) {
                            inter.align_storage(inter.args()[0], cl_elems);
                        }
                        std::vector<VarOrRVar> upd_order;
                        for (const Dim &d : inter.update(0).get_schedule().dims()) {
                            if (d.var != Var::outermost().name() && d.var != rf.helper_var_name) {
                                upd_order.push_back(d.is_rvar() ? VarOrRVar(RVar(d.var)) : VarOrRVar(Var(d.var)));
                            }
                        }
                        upd_order.emplace_back(Var(rf.helper_var_name));
                        if (upd_order.size() >= 2) {
                            inter.update(0).reorder(upd_order);
                        }
                        inter.parallel(Var(rf.helper_var_name));
                        inter.update(0).parallel(Var(rf.helper_var_name));
                    }
                }
            }

            // Splits.
            for (const auto &sp : st.splits) {
                if (sp.factor <= 0 ||
                    sp.old_var.empty() ||
                    sp.outer_var.empty() ||
                    sp.inner_var.empty() ||
                    sp.outer_var == sp.inner_var) {
                    continue;
                }
                if (st.rfactor.enabled && st.stage_index >= 1 && sp.is_rvar && sp.old_var == st.rfactor.rvar_name) {
                    continue;
                }
                const Dim *d = find_stage_dim(stage, sp.old_var);
                if (!d) {
                    continue;
                }
                const bool is_rv = d->is_rvar();
                const TailStrategy tail = sanitize_tail_strategy(sp.tail, is_rv, st.stage_index);
                if (is_rv) {
                    stage.split(RVar(sp.old_var), RVar(sp.outer_var), RVar(sp.inner_var), sp.factor, tail);
                } else {
                    stage.split(Var(sp.old_var), Var(sp.outer_var), Var(sp.inner_var), sp.factor, tail);
                }
            }

            auto apply_fuses = [&]() {
                for (const auto &fu : st.fuses) {
                    if (fu.var1.empty() || fu.var2.empty() || fu.fused_var.empty() || fu.var1 == fu.var2) {
                        continue;
                    }
                    const Dim *d1 = find_stage_dim(stage, fu.var1);
                    const Dim *d2 = find_stage_dim(stage, fu.var2);
                    if (!d1 || !d2 || d1->is_rvar() != d2->is_rvar()) {
                        continue;
                    }
                    if (d1->is_rvar()) {
                        stage.fuse(RVar(fu.var1), RVar(fu.var2), RVar(fu.fused_var));
                    } else {
                        stage.fuse(Var(fu.var1), Var(fu.var2), Var(fu.fused_var));
                    }
                }
            };

            auto apply_reorder = [&]() {
                if (st.reorder_vars.size() < 2) {
                    return;
                }
                std::vector<VarOrRVar> order;
                std::set<std::string> seen_dims;
                for (size_t ri = 0; ri < st.reorder_vars.size(); ++ri) {
                    std::string vname = st.reorder_vars[ri];
                    if (st.rfactor.enabled && st.stage_index >= 1 && vname == st.rfactor.rvar_name) {
                        vname = st.rfactor.outer_rvar_name;
                    }
                    if (vname == "__outermost") {
                        if (ri + 1 == st.reorder_vars.size() && !seen_dims.count("__outermost")) {
                            seen_dims.insert("__outermost");
                            order.emplace_back(Var::outermost());
                        }
                        continue;
                    }
                    const Dim *d = find_stage_dim(stage, vname);
                    if (!d || seen_dims.count(d->var)) {
                        continue;
                    }
                    seen_dims.insert(d->var);
                    order.push_back(d->is_rvar() ? VarOrRVar(RVar(vname)) : VarOrRVar(Var(vname)));
                }
                if (order.size() >= 2) {
                    stage.reorder(order);
                }
            };

            if (should_reorder_before_fuse(stage, st)) {
                apply_reorder();
                apply_fuses();
            } else {
                apply_fuses();
                apply_reorder();
            }

            if (st.allow_race_conditions) {
                stage.allow_race_conditions();
            }
            if (st.use_atomic) {
                stage.atomic();
            }
            if (spec.never_partition_all) {
                stage.never_partition_all();
            }

            int gpu_block_count = 0;
            int gpu_thread_count = 0;
            for (const auto &b : st.bindings) {
                if (b.annotation == LoopAnnotation::Serial || b.var.empty()) {
                    continue;
                }
                if (b.var != "__outermost" && find_stage_dim(stage, b.var) == nullptr) {
                    continue;
                }
                const VarOrRVar loop_var = make_stage_var_or_rvar(stage, b.var, b.is_rvar);
                switch (b.annotation) {
                case LoopAnnotation::Serial:
                    break;
                case LoopAnnotation::Vectorize:
                    stage.vectorize(loop_var);
                    break;
                case LoopAnnotation::Parallel:
                    stage.parallel(loop_var);
                    break;
                case LoopAnnotation::Unroll:
                    stage.unroll(loop_var);
                    break;
                case LoopAnnotation::GPUBlock:
                    if (gpu_block_count < 3) {
                        stage.gpu_blocks(loop_var);
                        ++gpu_block_count;
                    }
                    break;
                case LoopAnnotation::GPUThread:
                    if (gpu_thread_count < 3) {
                        stage.gpu_threads(loop_var);
                        ++gpu_thread_count;
                    }
                    break;
                case LoopAnnotation::GPULane:
                    stage.gpu_lanes(loop_var);
                    break;
                }
            }
        }

        // Mark any untouched update definitions explicitly so Halide does not emit
        // spurious unscheduled-update warnings when stage 0 was scheduled.
        bool any_stage_touched = f.function().has_pure_definition() && f.function().definition().schedule().touched();
        for (int u = 0; u < f.num_update_definitions(); ++u) {
            any_stage_touched = any_stage_touched || f.function().update(u).schedule().touched();
        }
        if (any_stage_touched) {
            for (int u = 0; u < f.num_update_definitions(); ++u) {
                if (!f.function().update(u).schedule().touched()) {
                    f.update(u).unscheduled();
                }
            }
        }
    }

    // Pass 2: Placement (compute_root / compute_at / store_at / hoist_storage)
    // and sibling stage fusion (compute_with) in reverse topological order.
    for (size_t idx : rev_order) {
        const FuncScheduleSpec &spec = funcs[idx];
        Func &f = idx_to_func[idx];
        const bool is_output = output_names.count(f.name()) > 0;

        if (is_output) {
            f.compute_root();
            continue;
        }

        switch (spec.placement) {
        case PlacementKind::ComputeInline:
            if (f.function().is_pure() && f.function().can_be_inlined()) {
                f.compute_inline();
            }
            break;

        case PlacementKind::ComputeRoot:
            f.compute_root();
            break;

        case PlacementKind::ComputeAt: {
            auto cons_it = name_to_func.find(spec.compute_at_func);
            if (cons_it == name_to_func.end() || spec.compute_at_var.empty()) {
                f.compute_root();
            } else {
                const Func &cons = cons_it->second;
                apply_compute_at_target(f, cons, spec.compute_at_var);
                if (spec.hoist_storage && !f.is_extern()) {
                    const std::string hoist_var = resolve_legal_hoist_var(cons, spec.compute_at_var);
                    if (!hoist_var.empty() && hoist_var != spec.compute_at_var) {
                        apply_hoist_storage_target(f, cons, hoist_var);
                    }
                }
            }
            break;
        }

        case PlacementKind::StoreAtComputeAt: {
            auto comp_it = name_to_func.find(spec.compute_at_func);
            const std::string &store_func_name = spec.store_at_func.empty() ? spec.compute_at_func : spec.store_at_func;
            auto store_it = name_to_func.find(store_func_name);
            if (comp_it == name_to_func.end() || spec.compute_at_var.empty()) {
                f.compute_root();
            } else {
                const Func &comp_cons = comp_it->second;
                const bool has_distinct_store = (store_it != name_to_func.end() && !spec.store_at_var.empty());
                if (has_distinct_store) {
                    apply_store_at_target(f, store_it->second, spec.store_at_var);
                }
                apply_compute_at_target(f, comp_cons, spec.compute_at_var);
                if (spec.hoist_storage && !f.is_extern() && spec.store_at_var != "__root") {
                    const Func &anchor_cons = has_distinct_store ? store_it->second : comp_cons;
                    const std::string &anchor_var = has_distinct_store ? spec.store_at_var : spec.compute_at_var;
                    const std::string hoist_var = resolve_legal_hoist_var(anchor_cons, anchor_var);
                    if (!hoist_var.empty() && hoist_var != anchor_var) {
                        apply_hoist_storage_target(f, anchor_cons, hoist_var);
                    }
                }
            }
            break;
        }
        }
    }

    for (size_t idx : rev_order) {
        const FuncScheduleSpec &spec = funcs[idx];
        if (spec.placement == PlacementKind::ComputeInline ||
            spec.compute_with_func.empty() ||
            spec.compute_with_var.empty() ||
            spec.compute_with_func == spec.func_name) {
            continue;
        }
        Func &f = idx_to_func[idx];
        if (f.is_extern() || !f.function().has_pure_definition()) {
            continue;
        }
        auto peer_it = name_to_func.find(spec.compute_with_func);
        if (peer_it == name_to_func.end() ||
            peer_it->second.is_extern() ||
            !peer_it->second.function().has_pure_definition()) {
            continue;
        }
        const VarOrRVar cw_var = make_stage_var_or_rvar(Stage(f), spec.compute_with_var, false);
        Stage(f).compute_with(Stage(peer_it->second), cw_var, spec.compute_with_align);
    }
}

std::string ScheduleTree::serialize_text() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(17);

    oss << "PGAS_SCHEDULE_TREE_V1\n";
    oss << "funcs " << funcs.size() << "\n";

    for (const auto &f : funcs) {
        oss << "func " << f.func_index << " ";
        write_quoted(oss, f.func_name);
        oss << " " << placement_to_str(f.placement) << " ";
        write_quoted(oss, f.compute_at_func);
        oss << " ";
        write_quoted(oss, f.compute_at_var);
        oss << " ";
        write_quoted(oss, f.store_at_func);
        oss << " ";
        write_quoted(oss, f.store_at_var);
        oss << " " << (f.hoist_storage ? 1 : 0)
            << " " << (f.never_partition_all ? 1 : 0)
            << " " << memory_type_to_str(f.memory_type) << "\n";

        oss << "  storage_order " << f.storage_order.size();
        for (const auto &s : f.storage_order) {
            oss << " ";
            write_quoted(oss, s);
        }
        oss << "\n";

        oss << "  align ";
        write_quoted(oss, f.align_dim_var);
        oss << " " << f.align_modulus << "\n";

        if (f.fold_storage.has_value()) {
            oss << "  fold 1 ";
            write_quoted(oss, f.fold_storage->dim_var);
            oss << " " << f.fold_storage->factor
                << " " << (f.fold_storage->fold_forward ? 1 : 0) << "\n";
        } else {
            oss << "  fold 0\n";
        }

        oss << "  compute_with ";
        write_quoted(oss, f.compute_with_func);
        oss << " ";
        write_quoted(oss, f.compute_with_var);
        oss << " " << align_strategy_to_str(f.compute_with_align) << "\n";

        oss << "  annotations "
            << f.tile_x << " "
            << f.tile_y << " "
            << f.unroll_factor << " "
            << f.est_l1_bytes << " "
            << f.est_l2_bytes << " "
            << f.est_tlb_pages << " ";
        if (std::isnan(f.est_roofline_ns)) {
            oss << "nan";
        } else if (std::isinf(f.est_roofline_ns)) {
            oss << (f.est_roofline_ns < 0.0 ? "-inf" : "inf");
        } else {
            oss << f.est_roofline_ns;
        }
        oss << "\n";

        oss << "  stages " << f.stages.size() << "\n";
        for (const auto &st : f.stages) {
            oss << "    stage " << st.stage_index
                << " " << (st.use_atomic ? 1 : 0)
                << " " << (st.allow_race_conditions ? 1 : 0) << "\n";

            oss << "      rfactor " << (st.rfactor.enabled ? 1 : 0) << " ";
            write_quoted(oss, st.rfactor.rvar_name);
            oss << " ";
            write_quoted(oss, st.rfactor.outer_rvar_name);
            oss << " ";
            write_quoted(oss, st.rfactor.inner_rvar_name);
            oss << " ";
            write_quoted(oss, st.rfactor.helper_var_name);
            oss << " " << st.rfactor.factor
                << " " << (st.rfactor.vectorize_intermediate ? 1 : 0) << "\n";

            oss << "      splits " << st.splits.size() << "\n";
            for (const auto &sp : st.splits) {
                oss << "        split ";
                write_quoted(oss, sp.old_var);
                oss << " ";
                write_quoted(oss, sp.outer_var);
                oss << " ";
                write_quoted(oss, sp.inner_var);
                oss << " " << sp.factor
                    << " " << tail_to_str(sp.tail)
                    << " " << (sp.is_rvar ? 1 : 0) << "\n";
            }

            oss << "      fuses " << st.fuses.size() << "\n";
            for (const auto &fu : st.fuses) {
                oss << "        fuse ";
                write_quoted(oss, fu.var1);
                oss << " ";
                write_quoted(oss, fu.var2);
                oss << " ";
                write_quoted(oss, fu.fused_var);
                oss << "\n";
            }

            oss << "      reorder " << st.reorder_vars.size();
            for (const auto &rv : st.reorder_vars) {
                oss << " ";
                write_quoted(oss, rv);
            }
            oss << "\n";

            oss << "      bindings " << st.bindings.size() << "\n";
            for (const auto &b : st.bindings) {
                oss << "        bind ";
                write_quoted(oss, b.var);
                oss << " " << annotation_to_str(b.annotation)
                    << " " << (b.is_rvar ? 1 : 0) << "\n";
            }
        }
    }

    return oss.str();
}

ScheduleTree ScheduleTree::deserialize_text(const std::string &text) {
    TextTokenizer tok(text);
    tok.expect("PGAS_SCHEDULE_TREE_V1");
    tok.expect("funcs");
    const size_t n_funcs = tok.read_size();

    ScheduleTree tree;
    tree.funcs.reserve(n_funcs);

    for (size_t i = 0; i < n_funcs; ++i) {
        FuncScheduleSpec f;
        tok.expect("func");
        f.func_index = tok.read_int();
        f.func_name = tok.read_quoted();
        f.placement = placement_from_str(tok.read_word());
        f.compute_at_func = tok.read_quoted();
        f.compute_at_var = tok.read_quoted();
        f.store_at_func = tok.read_quoted();
        f.store_at_var = tok.read_quoted();
        f.hoist_storage = tok.read_bool();
        f.never_partition_all = tok.read_bool();
        f.memory_type = memory_type_from_str(tok.read_word());

        tok.expect("storage_order");
        const size_t n_so = tok.read_size();
        f.storage_order.reserve(n_so);
        for (size_t j = 0; j < n_so; ++j) {
            f.storage_order.push_back(tok.read_quoted());
        }

        tok.expect("align");
        f.align_dim_var = tok.read_quoted();
        f.align_modulus = tok.read_int();

        tok.expect("fold");
        if (tok.read_bool()) {
            StorageFoldSpec fold;
            fold.dim_var = tok.read_quoted();
            fold.factor = tok.read_int();
            fold.fold_forward = tok.read_bool();
            f.fold_storage = std::move(fold);
        } else {
            f.fold_storage = std::nullopt;
        }

        tok.expect("compute_with");
        f.compute_with_func = tok.read_quoted();
        f.compute_with_var = tok.read_quoted();
        f.compute_with_align = align_strategy_from_str(tok.read_word());

        tok.expect("annotations");
        f.tile_x = tok.read_int();
        f.tile_y = tok.read_int();
        f.unroll_factor = tok.read_int();
        f.est_l1_bytes = tok.read_u64();
        f.est_l2_bytes = tok.read_u64();
        f.est_tlb_pages = tok.read_u64();
        f.est_roofline_ns = tok.read_double();

        tok.expect("stages");
        const size_t n_stages = tok.read_size();
        f.stages.reserve(n_stages);

        for (size_t s = 0; s < n_stages; ++s) {
            StageScheduleSpec st;
            tok.expect("stage");
            st.stage_index = tok.read_int();
            st.use_atomic = tok.read_bool();
            st.allow_race_conditions = tok.read_bool();

            tok.expect("rfactor");
            st.rfactor.enabled = tok.read_bool();
            st.rfactor.rvar_name = tok.read_quoted();
            st.rfactor.outer_rvar_name = tok.read_quoted();
            st.rfactor.inner_rvar_name = tok.read_quoted();
            st.rfactor.helper_var_name = tok.read_quoted();
            st.rfactor.factor = tok.read_int();
            st.rfactor.vectorize_intermediate = tok.read_bool();

            tok.expect("splits");
            const size_t n_splits = tok.read_size();
            st.splits.reserve(n_splits);
            for (size_t k = 0; k < n_splits; ++k) {
                SplitDirective sp;
                tok.expect("split");
                sp.old_var = tok.read_quoted();
                sp.outer_var = tok.read_quoted();
                sp.inner_var = tok.read_quoted();
                sp.factor = tok.read_int();
                sp.tail = tail_from_str(tok.read_word());
                sp.is_rvar = tok.read_bool();
                st.splits.push_back(std::move(sp));
            }

            tok.expect("fuses");
            const size_t n_fuses = tok.read_size();
            st.fuses.reserve(n_fuses);
            for (size_t k = 0; k < n_fuses; ++k) {
                FuseDirective fu;
                tok.expect("fuse");
                fu.var1 = tok.read_quoted();
                fu.var2 = tok.read_quoted();
                fu.fused_var = tok.read_quoted();
                st.fuses.push_back(std::move(fu));
            }

            tok.expect("reorder");
            const size_t n_ro = tok.read_size();
            st.reorder_vars.reserve(n_ro);
            for (size_t k = 0; k < n_ro; ++k) {
                st.reorder_vars.push_back(tok.read_quoted());
            }

            tok.expect("bindings");
            const size_t n_bind = tok.read_size();
            st.bindings.reserve(n_bind);
            for (size_t k = 0; k < n_bind; ++k) {
                LoopBinding b;
                tok.expect("bind");
                b.var = tok.read_quoted();
                b.annotation = annotation_from_str(tok.read_word());
                b.is_rvar = tok.read_bool();
                st.bindings.push_back(std::move(b));
            }

            f.stages.push_back(std::move(st));
        }

        tree.funcs.push_back(std::move(f));
    }

    return tree;
}

ScheduleTree ScheduleTree::lift_from_pipeline(const Pipeline &pipeline,
                                              const DAGInfo &dag,
                                              int *num_touched_funcs_out,
                                              int *num_nontrivial_funcs_out) {
    (void)pipeline;
    ScheduleTree lifted;
    const size_t n_funcs = dag.nodes.size();
    lifted.funcs.resize(n_funcs);

    const std::string undef_var = LoopLevel().var_name();
    const std::string inline_var = LoopLevel::inlined().var_name();
    const std::string root_var = LoopLevel::root().var_name();

    int num_touched = 0;
    int num_nontrivial = 0;

    auto map_for_type = [](ForType ft) -> LoopAnnotation {
        switch (ft) {
        case ForType::Vectorized:
            return LoopAnnotation::Vectorize;
        case ForType::Parallel:
            return LoopAnnotation::Parallel;
        case ForType::Unrolled:
            return LoopAnnotation::Unroll;
        case ForType::GPUBlock:
            return LoopAnnotation::GPUBlock;
        case ForType::GPUThread:
            return LoopAnnotation::GPUThread;
        case ForType::GPULane:
            return LoopAnnotation::GPULane;
        default:
            return LoopAnnotation::Serial;
        }
    };

    for (size_t i = 0; i < n_funcs; ++i) {
        const FuncNode &node = dag.nodes[i];
        FuncScheduleSpec &spec = lifted.funcs[i];
        spec.func_index = static_cast<int>(i);
        spec.func_name = node.name;

        if (!node.func.get_contents().defined() || node.is_extern) {
            spec.placement = PlacementKind::ComputeRoot;
            if (node.is_extern) {
                spec.lock_mask = ScheduleLock::All;
            }
            continue;
        }

        const bool is_raw_input_wrapper = (node.is_wrapper && node.producers.empty());
        if (!is_raw_input_wrapper) {
            ++num_nontrivial;
        }

        const Function &fn = node.func;
        const FuncSchedule &fs = fn.schedule();

        bool any_stage_touched = false;
        if (fn.has_pure_definition()) {
            const StageSchedule &ss0 = fn.definition().schedule();
            any_stage_touched = ss0.touched() || !ss0.splits().empty() ||
                                ss0.atomic() || ss0.allow_race_conditions();
        }
        for (size_t u = 0; u < fn.updates().size(); ++u) {
            const StageSchedule &ssu = fn.updates()[u].schedule();
            if (ssu.touched() || !ssu.splits().empty() ||
                ssu.atomic() || ssu.allow_race_conditions()) {
                any_stage_touched = true;
            }
        }

        // Lift placement (compute_level / store_level / hoist_storage_level) without calling
        // LoopLevel::defined(), is_inlined(), or is_root(), all of which invoke check_locked().
        const LoopLevel &cl = fs.compute_level();
        const LoopLevel &sl = fs.store_level();
        const LoopLevel &hl = fs.hoist_storage_level();

        const bool cl_is_undef = (cl.var_name() == undef_var);
        const bool cl_is_inline = cl_is_undef || (cl.var_name() == inline_var);
        const bool cl_is_root = !cl_is_undef && (cl.var_name() == root_var);
        const bool sl_is_undef = (sl.var_name() == undef_var);
        const bool sl_is_inline = sl_is_undef || (sl.var_name() == inline_var);
        const bool sl_is_root = !sl_is_undef && (sl.var_name() == root_var);

        bool explicit_placement = false;
        if (node.is_output) {
            spec.placement = PlacementKind::ComputeRoot;
            if (cl_is_root || any_stage_touched) {
                explicit_placement = true;
            }
        } else if (!cl_is_inline) {
            explicit_placement = true;
            if (cl_is_root) {
                spec.placement = PlacementKind::ComputeRoot;
            } else {
                spec.compute_at_func = cl.func_name();
                spec.compute_at_var = short_dim_name(cl.var_name());
                if (!sl_is_inline &&
                    (sl_is_root || sl.func_name() != cl.func_name() ||
                     short_dim_name(sl.var_name()) != short_dim_name(cl.var_name()))) {
                    spec.placement = PlacementKind::StoreAtComputeAt;
                    spec.store_at_func = sl_is_root ? cl.func_name() : sl.func_name();
                    spec.store_at_var = sl_is_root ? "__root" : short_dim_name(sl.var_name());
                } else {
                    spec.placement = PlacementKind::ComputeAt;
                }
            }
        } else if (any_stage_touched) {
            explicit_placement = true;
            spec.placement = PlacementKind::ComputeRoot;
        } else {
            spec.placement = fn.can_be_inlined() ? PlacementKind::ComputeInline : PlacementKind::ComputeRoot;
        }

        if (hl.var_name() != undef_var && hl.var_name() != inline_var) {
            spec.hoist_storage = true;
            explicit_placement = true;
        }

        // Lift storage layout, alignment, folding, memory_type, and compute_with.
        bool explicit_storage = false;
        if (fs.memory_type() != MemoryType::Auto) {
            spec.memory_type = fs.memory_type();
            explicit_storage = true;
        }

        const auto &sdims = fs.storage_dims();
        const auto &pargs = fn.args();
        if (sdims.size() >= 2 && sdims.size() == pargs.size()) {
            bool reordered = false;
            for (size_t d = 0; d < sdims.size(); ++d) {
                if (sdims[d].var != pargs[d]) {
                    reordered = true;
                    break;
                }
            }
            if (reordered) {
                for (const StorageDim &sd : sdims) {
                    spec.storage_order.push_back(sd.var);
                }
                explicit_storage = true;
            }
        }
        for (const StorageDim &sd : sdims) {
            if (sd.alignment.defined()) {
                if (auto al = as_const_int(simplify(sd.alignment)); al && *al > 1) {
                    spec.align_dim_var = sd.var;
                    spec.align_modulus = static_cast<int>(*al);
                    explicit_storage = true;
                }
            }
            if (sd.fold_factor.defined()) {
                if (auto ff = as_const_int(simplify(sd.fold_factor)); ff && *ff > 1) {
                    spec.fold_storage = StorageFoldSpec{sd.var, static_cast<int>(*ff), sd.fold_forward};
                    explicit_storage = true;
                }
            }
        }

        if (fn.has_pure_definition()) {
            const FuseLoopLevel &fll = fn.definition().schedule().fuse_level();
            if (fll.level.var_name() != undef_var &&
                fll.level.var_name() != inline_var &&
                fll.level.var_name() != root_var &&
                !fll.level.func_name().empty()) {
                spec.compute_with_func = fll.level.func_name();
                spec.compute_with_var = short_dim_name(fll.level.var_name());
                explicit_storage = true;
            }
        }

        // Lift stage splits, fuses, reorders, and bindings (stripping Halide's internal
        // dot-qualified lineage prefixes via `short_dim_name(...)`).
        auto lift_stage = [&](int s_idx, const Definition &def) {
            if (!def.defined()) {
                return;
            }
            const StageSchedule &ss = def.schedule();
            if (!ss.touched() && ss.splits().empty() && !ss.atomic() && !ss.allow_race_conditions()) {
                return;
            }

            StageScheduleSpec st;
            st.stage_index = s_idx;
            st.use_atomic = ss.atomic();
            st.allow_race_conditions = ss.allow_race_conditions();

            std::set<std::string> rvar_names;
            for (const ReductionVariable &rv : ss.rvars()) {
                rvar_names.insert(short_dim_name(rv.var));
            }

            std::map<std::string, int> inner_split_factors;
            std::map<std::string, std::string> root_origin_of;
            for (const std::string &a : pargs) {
                root_origin_of[a] = a;
            }

            for (const Split &sp : ss.splits()) {
                if (sp.split_type == Split::SplitVar) {
                    const std::string old_v = short_dim_name(sp.old_var);
                    const std::string outer_v = short_dim_name(sp.outer);
                    const std::string inner_v = short_dim_name(sp.inner);
                    auto fc = sp.factor.defined() ? as_const_int(simplify(sp.factor)) : std::nullopt;
                    int factor = (fc && *fc >= 2) ? static_cast<int>(*fc) : 2;
                    bool is_rv = rvar_names.count(old_v) > 0;
                    if (is_rv) {
                        rvar_names.insert(outer_v);
                        rvar_names.insert(inner_v);
                    }
                    auto oit = root_origin_of.find(old_v);
                    if (oit != root_origin_of.end()) {
                        const std::string orig = oit->second;
                        root_origin_of[outer_v] = orig;
                        root_origin_of[inner_v] = orig;
                    }
                    inner_split_factors[inner_v] = factor;
                    st.splits.push_back(SplitDirective{
                        old_v, outer_v, inner_v, factor, sp.tail, is_rv});
                } else if (sp.split_type == Split::FuseVars) {
                    const std::string in_v = short_dim_name(sp.inner);
                    const std::string out_v = short_dim_name(sp.outer);
                    const std::string fused_v = short_dim_name(sp.old_var);
                    if (rvar_names.count(in_v) || rvar_names.count(out_v)) {
                        rvar_names.insert(fused_v);
                    }
                    st.fuses.push_back(FuseDirective{in_v, out_v, fused_v});
                }
            }

            bool all_never_partition = false;
            int pure_dim_cnt = 0;
            int never_part_cnt = 0;
            int unroll_prod = 1;

            for (const Dim &d : ss.dims()) {
                if (d.var == Var::outermost().name()) {
                    continue;
                }
                const std::string short_v = short_dim_name(d.var);
                st.reorder_vars.push_back(short_v);
                if (!d.is_rvar()) {
                    ++pure_dim_cnt;
                    if (d.partition_policy == Partition::Never) {
                        ++never_part_cnt;
                    }
                }
                LoopAnnotation ann = map_for_type(d.for_type);
                if (ann != LoopAnnotation::Serial) {
                    st.bindings.push_back(LoopBinding{short_v, ann, d.is_rvar()});
                    if (ann == LoopAnnotation::Unroll && !d.is_rvar()) {
                        auto fit = inner_split_factors.find(short_v);
                        if (fit != inner_split_factors.end()) {
                            unroll_prod = std::min(64, unroll_prod * std::max(1, fit->second));
                        }
                    }
                }
            }
            all_never_partition = (pure_dim_cnt > 0 && never_part_cnt == pure_dim_cnt);
            if (s_idx == 0 && all_never_partition) {
                spec.never_partition_all = true;
            }
            if (s_idx == 0) {
                spec.unroll_factor = std::max(1, unroll_prod);
                for (const SplitDirective &sd : st.splits) {
                    if (!sd.is_rvar) {
                        auto oit = root_origin_of.find(sd.inner_var);
                        if (oit != root_origin_of.end()) {
                            if (!pargs.empty() && oit->second == pargs[0]) {
                                spec.tile_x = std::max(spec.tile_x, sd.factor);
                            } else if (pargs.size() >= 2 && oit->second == pargs[1]) {
                                spec.tile_y = std::max(spec.tile_y, sd.factor);
                            }
                        }
                    }
                }
            }

            spec.stages.push_back(std::move(st));
        };

        if (fn.has_pure_definition()) {
            lift_stage(0, fn.definition());
        }
        for (size_t u = 0; u < fn.updates().size(); ++u) {
            lift_stage(static_cast<int>(u + 1), fn.updates()[u]);
        }

        if (explicit_placement) {
            spec.lock_mask |= ScheduleLock::Placement;
        }
        if (explicit_storage) {
            spec.lock_mask |= ScheduleLock::Storage;
        }
        if (any_stage_touched) {
            spec.lock_mask |= (ScheduleLock::Placement | ScheduleLock::Stages | ScheduleLock::SplitFactors);
        }

        if (spec.lock_mask != ScheduleLock::None && !is_raw_input_wrapper) {
            ++num_touched;
        }
    }

    if (num_touched_funcs_out != nullptr) {
        *num_touched_funcs_out = num_touched;
    }
    if (num_nontrivial_funcs_out != nullptr) {
        *num_nontrivial_funcs_out = num_nontrivial;
    }
    return lifted;
}

}  // namespace PGAS
}  // namespace Autoscheduler
}  // namespace Internal
}  // namespace Halide
