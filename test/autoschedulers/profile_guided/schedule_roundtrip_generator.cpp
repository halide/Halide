#include "Halide.h"
#include "pgas_demo.schedule.h"

namespace {

using namespace Halide;

class PGASDemoRoundtrip : public Halide::Generator<PGASDemoRoundtrip> {
public:
    Input<Buffer<float, 3>> input{"input"};
    Input<Buffer<float, 1>> bias{"bias"};
    Output<Buffer<float, 3>> output{"output"};

    void generate() {
        const int W = 256, H = 256, C = 3;
        Var x("x"), y("y"), c("c");

        Func clamped = BoundaryConditions::repeat_edge(input, {{0, W}, {0, H}, {0, C}});

        Func blur_x("blur_x");
        blur_x(x, y, c) = 0.25f * (clamped(x - 1, y, c) + 2.0f * clamped(x, y, c) + clamped(x + 1, y, c));

        Func blur_y("blur_y");
        blur_y(x, y, c) = 0.25f * (blur_x(x, y - 1, c) + 2.0f * blur_x(x, y, c) + blur_x(x, y + 1, c));

        Func sharpen("sharpen");
        sharpen(x, y, c) = clamp(2.0f * clamped(x, y, c) - blur_y(x, y, c) + bias(c), 0.0f, 1.0f);

        output(x, y, c) = sharpen(x, y, c);

        input.set_estimates({{0, W}, {0, H}, {0, C}});
        bias.set_estimates({{0, C}});
        output.set_estimates({{0, W}, {0, H}, {0, C}});

        if (!using_autoscheduler()) {
            apply_schedule_pgas_demo(get_pipeline(), get_target());
        }
    }
};

}  // namespace

HALIDE_REGISTER_GENERATOR(PGASDemoRoundtrip, pgas_demo_roundtrip)
