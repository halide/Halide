#include "Halide.h"

namespace {

class VulkanVmaPipeline : public Halide::Generator<VulkanVmaPipeline> {
public:
    Input<Buffer<float, 2>> input{"input"};
    Input<float> scale{"scale"};
    Input<float> bias{"bias"};
    Output<Buffer<float, 2>> output{"output"};

    void generate() {
        using namespace Halide;
        Var x("x"), y("y");

        Func clamped = BoundaryConditions::repeat_edge(input);
        Func blurred("blurred");
        blurred(x, y) = (clamped(x - 1, y) + 2.0f * clamped(x, y) + clamped(x + 1, y)) * 0.25f;

        output(x, y) = blurred(x, y) * scale + bias;

        // Compute `blurred` in an intermediate GPU buffer so Halide exercises
        // temporary device buffer allocation/deallocation as well as scalar
        // uniform buffer allocation (`scale`, `bias`) and staging transfers.
        Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
        if (get_target().has_gpu_feature()) {
            blurred.compute_root().gpu_tile(x, y, xo, yo, xi, yi, 16, 16);
            output.compute_root().gpu_tile(x, y, xo, yo, xi, yi, 16, 16);
        } else {
            blurred.compute_root().vectorize(x, 8).parallel(y);
            output.compute_root().vectorize(x, 8).parallel(y);
        }
    }
};

}  // namespace

HALIDE_REGISTER_GENERATOR(VulkanVmaPipeline, vulkan_vma_pipeline)
