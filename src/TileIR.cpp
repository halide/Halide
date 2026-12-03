#include "TileIR.h"

namespace Halide {
namespace Internal {
namespace TileIR {

// --- Encoder (LEB128 varint) ---

void Encoder::write_byte(uint8_t b) {
    buf.push_back(b);
}

void Encoder::write_bytes(const uint8_t *data, size_t len) {
    buf.insert(buf.end(), data, data + len);
}

void Encoder::write_varint(uint64_t val) {
    do {
        uint8_t byte = val & 0x7F;
        val >>= 7;
        if (val != 0) {
            byte |= 0x80;
        }
        write_byte(byte);
    } while (val != 0);
}

void Encoder::write_signed_varint(int64_t val) {
    uint64_t uval = (static_cast<uint64_t>(val) << 1) ^
                    static_cast<uint64_t>(val >> 63);
    write_varint(uval);
}

void Encoder::align_to(uint64_t alignment) {
    if (alignment < 2) {
        return;
    }
    uint64_t pos = buf.size();
    uint64_t padding = (alignment - (pos % alignment)) % alignment;
    for (uint64_t i = 0; i < padding; i++) {
        write_byte(kAlignmentByte);
    }
}

void Encoder::write_section(uint8_t id, uint64_t alignment, const Encoder &contents) {
    // The high bit of the id flags that an alignment follows.
    write_byte(id | 0x80);
    write_varint(contents.size());
    write_varint(alignment);
    align_to(alignment);
    write_bytes(contents);
}

// --- StringTable ---

uint32_t StringTable::add(const std::string &s) {
    auto [it, inserted] = index_map.emplace(s, (uint32_t)strings.size());
    if (inserted) {
        strings.push_back(s);
    }
    return it->second;
}

void StringTable::encode(Encoder &enc) const {
    Encoder section;
    section.write_varint(strings.size());
    section.align_to(4);
    uint32_t offset = 0;
    for (const auto &s : strings) {
        section.write_le(offset);
        offset += (uint32_t)s.size();
    }
    for (const auto &s : strings) {
        section.write_bytes((const uint8_t *)s.data(), s.size());
    }
    enc.write_section(SectionString, 4, section);
}

// --- TypeTable ---

uint32_t TypeTable::intern(const TypeEntry &entry) {
    auto [it, inserted] = type_map.emplace(entry, (uint32_t)types.size());
    if (inserted) {
        types.push_back(entry);
    }
    return it->second;
}

uint32_t TypeTable::add_scalar(const Halide::Type &t) {
    TypeTag tag;
    if (t.bits() == 0) {
        tag = TypeI32;
    } else if (t.is_bool()) {
        tag = TypeI1;
    } else if (t.is_int() || t.is_uint()) {
        switch (t.bits()) {
        case 8:
            tag = TypeI8;
            break;
        case 16:
            tag = TypeI16;
            break;
        case 32:
            tag = TypeI32;
            break;
        case 64:
            tag = TypeI64;
            break;
        default:
            tag = TypeI32;
            break;
        }
    } else if (t.is_bfloat()) {
        tag = TypeBF16;
    } else if (t.is_float()) {
        switch (t.bits()) {
        case 16:
            tag = TypeF16;
            break;
        case 32:
            tag = TypeF32;
            break;
        case 64:
            tag = TypeF64;
            break;
        default:
            tag = TypeF32;
            break;
        }
    } else {
        tag = TypeI32;
    }

    return intern({tag});
}

uint32_t TypeTable::add_tile(const std::vector<int64_t> &shape, uint32_t scalar_type_idx) {
    return intern({TypeTile, scalar_type_idx, shape});
}

uint32_t TypeTable::add_pointer(uint32_t pointee_type_idx) {
    return intern({TypePointer, pointee_type_idx});
}

uint32_t TypeTable::add_token() {
    return intern({TypeToken});
}

uint32_t TypeTable::add_function(const std::vector<uint32_t> &param_type_idxs,
                                 const std::vector<uint32_t> &result_type_idxs) {
    TypeEntry entry{TypeFunction};
    entry.params = param_type_idxs;
    entry.results = result_type_idxs;
    return intern(entry);
}

uint32_t TypeTable::add_tensor_view(uint32_t element_type_idx,
                                    const std::vector<int64_t> &shape,
                                    const std::vector<int64_t> &strides) {
    return intern({TypeTensorView, element_type_idx, shape, strides});
}

uint32_t TypeTable::add_partition_view(const std::vector<int32_t> &tile_shape,
                                       uint32_t tensor_view_idx,
                                       const std::vector<int32_t> &dim_map) {
    TypeEntry entry{TypePartitionView, tensor_view_idx};
    entry.tile_shape = tile_shape;
    entry.dim_map = dim_map;
    return intern(entry);
}

namespace {

// Round up to the next power of two. Returns x if already a power of two.
int64_t next_power_of_two(int64_t x) {
    int64_t p = 1;
    while (p < x) {
        p *= 2;
    }
    return p;
}

}  // namespace

uint32_t TypeTable::get_type_idx(const Halide::Type &t) {
    // In Tile IR, all values are tiles. Scalar Halide types map to
    // scalar tiles (rank-0 tile = tile<scalar_type>), and vector types
    // map to 1-D tiles (tile<Nxscalar_type>).
    // Tile IR requires all tile dimensions to be powers of two.
    // Non-power-of-2 vector widths (from intermediate vectorization)
    // are padded up; the extra lanes contain unused values.
    uint32_t scalar_idx = add_scalar(t.element_of());
    if (t.lanes() > 1) {
        return add_tile({next_power_of_two(t.lanes())}, scalar_idx);
    }
    // Scalar tile = tile with empty shape
    return add_tile({}, scalar_idx);
}

uint32_t TypeTable::get_1d_tile_type_idx(const Halide::Type &elem_type, int lanes) {
    uint32_t scalar_idx = add_scalar(elem_type.element_of());
    return add_tile({next_power_of_two(lanes)}, scalar_idx);
}

void TypeTable::encode(Encoder &enc) const {
    Encoder data;
    std::vector<uint32_t> offsets;
    auto write_list = [&](const auto &v, auto write_elem) {
        data.write_varint(v.size());
        for (auto x : v) {
            write_elem(x);
        }
    };
    auto varint = [&](uint64_t x) { data.write_varint(x); };
    auto le = [&](auto x) { data.write_le(x); };

    for (const auto &t : types) {
        offsets.push_back((uint32_t)data.size());
        data.write_byte((uint8_t)t.tag);
        switch (t.tag) {
        case TypeTile:
            data.write_varint(t.aux1);
            write_list(t.shape, le);
            break;
        case TypePointer:
            data.write_varint(0);  // flags: no ptr_attr
            data.write_varint(t.aux1);
            break;
        case TypeFunction:
            write_list(t.params, varint);
            write_list(t.results, varint);
            break;
        case TypeTensorView:
            data.write_varint(0);  // flags: no ptr_attr
            data.write_varint(t.aux1);
            write_list(t.shape, le);
            write_list(t.strides, le);
            break;
        case TypePartitionView:
            data.write_varint(0);  // flags: no padding value
            write_list(t.tile_shape, le);
            data.write_varint(t.aux1);
            write_list(t.dim_map, le);
            break;
        default:
            break;
        }
    }

    Encoder section;
    section.write_varint(types.size());
    section.align_to(4);
    for (uint32_t off : offsets) {
        section.write_le(off);
    }
    section.write_bytes(data);
    enc.write_section(SectionType, 4, section);
}

// --- ConstantPool ---

uint32_t ConstantPool::add(const std::vector<uint8_t> &raw_data) {
    uint32_t idx = static_cast<uint32_t>(entries.size());
    entries.push_back(raw_data);
    return idx;
}

void ConstantPool::encode(Encoder &enc) const {
    if (entries.empty()) {
        return;
    }

    Encoder section;
    section.write_varint(entries.size());
    section.align_to(8);

    uint64_t offset = 0;
    for (const auto &entry : entries) {
        section.write_le(offset);
        Encoder size;
        size.write_varint(entry.size());
        offset += size.size() + entry.size();
    }
    for (const auto &entry : entries) {
        section.write_varint(entry.size());
        section.write_bytes(entry.data(), entry.size());
    }
    enc.write_section(SectionConstant, 8, section);
}

// --- Module ---

void Module::encode(std::vector<char> &output) {
    // The function table refers to the string and type tables, but follows
    // them, so build it first.
    Encoder func_section;
    func_section.write_varint(functions.size());
    for (const auto &func : functions) {
        const bool has_hints = !func.optimization_hints.empty() && (func.flags & FuncKindKernel);
        func_section.write_varint(func.name_idx);
        func_section.write_varint(func.func_type_idx);
        func_section.write_byte(func.flags | (has_hints ? FuncHasOptHints : 0));
        func_section.write_varint(0);  // functionLocIndex (no debug info)
        if (has_hints) {
            // An OptimizationHintsAttr wrapping an untagged dictionary from
            // arch to a DictionaryAttr of IntegerAttr hints.
            func_section.write_varint(AttrOptimizationHints);
            func_section.write_varint(func.optimization_hints.size());
            for (const auto &[arch, hints] : func.optimization_hints) {
                func_section.write_varint(strings.add(arch));
                func_section.write_varint(AttrDictionary);
                func_section.write_varint(hints.size());
                for (const auto &[name, value] : hints) {
                    func_section.write_varint(strings.add(name));
                    func_section.write_varint(AttrInteger);
                    func_section.write_varint(types.add_scalar(Halide::Int(32)));
                    func_section.write_varint((uint64_t)(uint32_t)value);
                }
            }
        }
        func_section.write_varint(func.body.size());
        func_section.write_bytes(func.body);
    }
    func_section.align_to(8);

    Encoder enc;
    enc.write_bytes(kMagic, sizeof(kMagic));
    enc.write_byte(kVersionMajor);
    enc.write_byte(kVersionMinor);
    enc.write_le<uint16_t>(kVersionTag);
    types.encode(enc);
    strings.encode(enc);
    constants.encode(enc);
    enc.write_section(SectionFunc, 8, func_section);
    enc.write_byte(SectionEndOfBytecode);

    const auto &data = enc.data();
    output.assign(data.begin(), data.end());
}

}  // namespace TileIR
}  // namespace Internal
}  // namespace Halide
