#include "Halide.h"
#include "halide_test_dirs.h"

// SpirvIR.h is an internal-only header (not part of the public Halide.h
// umbrella) used to construct SPIR-V modules for the Vulkan backend.
#include "SpirvIR.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace Halide;
using namespace Halide::Internal;
namespace fs = std::filesystem;

namespace {

void set_spirv_dump_file(const std::string &name) {
#ifdef _WIN32
    internal_assert(_putenv_s("HL_SPIRV_DUMP_FILE", name.c_str()) == 0);
#else
    internal_assert(setenv("HL_SPIRV_DUMP_FILE", name.c_str(), 1) == 0);
#endif
}

void verify_vulkan_spirv_version(const std::string &name, const Target &target,
                                 bool dynamic_workgroup, uint32_t expected_version) {
    Var x("x"), xo("xo"), xi("xi");
    ImageParam input(Int(32), 1, "input");
    Param<int> block_size("block_size");
    Func output(name);
    output(x) = input(x) + 1;
    if (dynamic_workgroup) {
        output.gpu_tile(x, xo, xi, block_size);
    } else {
        output.gpu_tile(x, xo, xi, 32);
    }

    for (const auto &entry : fs::directory_iterator(".")) {
        const fs::path path = entry.path();
        if (path.extension() == ".spv" && path.filename().string().rfind(name + "_k", 0) == 0) {
            fs::remove(path);
        }
    }

    set_spirv_dump_file(name + ".spv");
    if (dynamic_workgroup) {
        output.compile_to_object(get_test_tmp_dir() + name + ".obj", {input, block_size}, name, target);
    } else {
        output.compile_to_object(get_test_tmp_dir() + name + ".obj", {input}, name, target);
    }

    int modules = 0;
    for (const auto &entry : fs::directory_iterator(".")) {
        const fs::path path = entry.path();
        if (path.extension() != ".spv" || path.filename().string().rfind(name + "_k", 0) != 0) {
            continue;
        }
        ++modules;
        std::ifstream file(path, std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(file)), {});
        file.close();
        internal_assert(bytes.size() % sizeof(uint32_t) == 0);
        std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
        std::memcpy(words.data(), bytes.data(), bytes.size());
        internal_assert(words.size() >= 5 && words[0] == SpvMagicNumber);
        internal_assert(words[1] == expected_version)
            << "Expected SPIR-V version 0x" << std::hex << expected_version
            << ", got 0x" << words[1] << std::dec << " for target " << target.to_string() << "\n";
        fs::remove(path);
    }
    internal_assert(modules > 0) << "No SPIR-V dump for " << name << "\n";
}

}  // namespace

int main(int argc, char **argv) {
    SpvBinary binary;
    SpvInstruction label_inst = SpvFactory::label(777);
    internal_assert(label_inst.result_id() == 777);
    internal_assert(label_inst.op_code() == SpvOpLabel);
    label_inst.encode(binary);
    internal_assert(binary.size() == 2);  // encodes to 2x 32-bit words [Length|OpCode, ResultId]

    SpvBuilder builder;
    SpvId void_type_id = builder.reserve_id(SpvVoidTypeId);
    SpvInstruction void_inst = SpvFactory::void_type(void_type_id);
    builder.current_module().add_type(void_inst);

    SpvId int_type_id = builder.declare_type(Int(32));
    SpvId uint_type_id = builder.declare_type(UInt(32));
    SpvId float_type_id = builder.declare_type(Float(32));

    SpvBuilder::ParamTypes param_types = {int_type_id, uint_type_id, float_type_id};
    SpvId kernel_func_id = builder.add_function("kernel_func", void_type_id, param_types);
    SpvFunction kernel_func = builder.lookup_function(kernel_func_id);

    builder.enter_function(kernel_func);
    SpvId intrinsic_type_id = builder.declare_type(Type(Type::UInt, 32, 3));
    SpvId intrinsic_id = builder.declare_global_variable("InputVar", intrinsic_type_id, SpvStorageClassInput);

    SpvId output_type_id = builder.declare_type(Type(Type::UInt, 32, 1));
    SpvId output_id = builder.declare_global_variable("OutputVar", output_type_id, SpvStorageClassOutput);

    SpvBuilder::Variables entry_point_variables = {intrinsic_id, output_id};
    builder.add_entry_point(kernel_func_id, SpvExecutionModelKernel, entry_point_variables);

    SpvBuilder::Literals annotation_literals = {SpvBuiltInWorkgroupId};
    builder.add_annotation(intrinsic_id, SpvDecorationBuiltIn, annotation_literals);

    SpvId intrinsic_loaded_id = builder.reserve_id();
    builder.append(SpvFactory::load(intrinsic_type_id, intrinsic_loaded_id, intrinsic_id));

    float float_value = 32.0f;
    SpvId float_src_id = builder.add_constant(Float(32), &float_value);
    SpvId converted_value_id = builder.reserve_id(SpvResultId);
    builder.append(SpvFactory::convert(SpvOpConvertFToU, uint_type_id, converted_value_id, float_src_id));
    builder.append(SpvFactory::store(output_id, converted_value_id));
    builder.leave_function();

    binary.clear();
    builder.encode(binary);

    // Verify SPIR-V version selection and dynamic workgroup compilation for Vulkan targets.
    verify_vulkan_spirv_version("spirv_vk_v10", Target("host-vulkan-vk_v10"), false, 0x00010000);
    verify_vulkan_spirv_version("spirv_vk_v13", Target("host-vulkan-vk_v13"), true, 0x00010200);
    verify_vulkan_spirv_version("spirv_vk_v14", Target("host-vulkan-vk_v14"), true, 0x00010200);

    printf("Success!\n");
    return 0;
}
