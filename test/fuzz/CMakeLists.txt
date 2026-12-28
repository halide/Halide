if (NOT LIB_FUZZING_ENGINE)
    set(LIB_FUZZING_ENGINE "$ENV{LIB_FUZZING_ENGINE}")
endif ()

set(LIB_FUZZING_ENGINE "${LIB_FUZZING_ENGINE}"
    CACHE STRING "Extra link libraries arguments for fuzz tests."
)

# By default, the libfuzzer harness runs with a timeout of 1200 seconds.
# Let's dial that back:
# - Do 1000 fuzz runs for each test.
# - no single input should take more than 2 minutes
# - total time should take no more than 5 minutes
set(FUZZ_ARGS -runs=1000 -timeout=120 -max_total_time=300)

# These tests don't print "Success!" -- just succeed or fail based on the exit code
tests(
    GROUPS fuzz target_from_environment
    SOURCES
        codegen.cpp
        in_clone.cpp
        lossless_cast.cpp
        sliding_window.cpp
        widening_lerp.cpp
    ARGS ${FUZZ_ARGS}
    USE_EXIT_CODE_ONLY
)
set(FUZZ_TESTS ${TEST_NAMES})

tests(
    GROUPS fuzz multithreaded target_from_environment
    SOURCES thread_pool.cpp
    ARGS ${FUZZ_ARGS}
    USE_EXIT_CODE_ONLY
)
list(APPEND FUZZ_TESTS ${TEST_NAMES})

# Front-end-only fuzzers: their results do not depend on the Halide target.
# See doc/Testing.md.
tests(
    GROUPS fuzz
    SOURCES
        bounds.cpp
        cse.cpp
        deinterleave.cpp
        simplify.cpp
        solve.cpp
    ARGS ${FUZZ_ARGS}
    USE_EXIT_CODE_ONLY
)
list(APPEND FUZZ_TESTS ${TEST_NAMES})

# Check whether the configured toolchain can compile a libfuzzer test harness.
# If this fails, the user likely needs to set up their environment to use a
# compatible fuzzing engine (e.g. by setting up a toolchain file).
include(CMakePushCheckState)
cmake_push_check_state(RESET)
if (LIB_FUZZING_ENGINE)
    list(APPEND CMAKE_REQUIRED_LIBRARIES ${LIB_FUZZING_ENGINE})
endif ()
check_cxx_source_compiles(
    [[
#include <cstdint>
#include <cstddef>
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, std::size_t Size) {
  return 0;
}
]]
    HAVE_LIBFUZZER_FLAGS
)
cmake_pop_check_state()

add_library(Halide_fuzz OBJECT)
add_library(Halide::fuzz ALIAS Halide_fuzz)
target_sources(Halide_fuzz PRIVATE ExprInterpreter.cpp)
target_link_libraries(Halide_fuzz PRIVATE Halide::Halide Halide::Test)

target_sources(Halide_fuzz PRIVATE IRGraphCXXPrinter.cpp)
target_link_libraries(Halide_fuzz PRIVATE Halide::Test)

if (NOT HAVE_LIBFUZZER_FLAGS)
    if (LIB_FUZZING_ENGINE)
        message(
            FATAL_ERROR "Cannot set LIB_FUZZING_ENGINE when not building with -fsanitize=fuzzer or a compatible fuzzing engine."
        )
    endif ()
    target_sources(Halide_fuzz PRIVATE halide_fuzz_main.cpp halide_fuzz_main.h)
    target_compile_definitions(
        Halide_fuzz
        PUBLIC HALIDE_FUZZER_BACKEND=HALIDE_FUZZER_BACKEND_STDLIB
    )
else ()
    target_link_libraries(Halide_fuzz PUBLIC ${LIB_FUZZING_ENGINE})
    target_compile_definitions(
        Halide_fuzz
        PUBLIC HALIDE_FUZZER_BACKEND=HALIDE_FUZZER_BACKEND_LIBFUZZER
    )
endif ()


foreach (fuzzer IN LISTS FUZZ_TESTS)
    target_link_libraries("${fuzzer}" PRIVATE Halide::fuzz)
endforeach ()

# expr_interpreter.cpp and ir_graph_cxx_printer.cpp are plain correctness
# tests (their own main(), prints "Success!") rather than libFuzzer harnesses,
# so they get their own tests() call instead of joining the GROUPS fuzz
# sources above. They live here so they can #include their headers directly,
# with no extra include path needed.
tests(GROUPS correctness SOURCES expr_interpreter.cpp ir_graph_cxx_printer.cpp)
target_sources(correctness_expr_interpreter PRIVATE ExprInterpreter.cpp)
target_sources(correctness_ir_graph_cxx_printer PRIVATE IRGraphCXXPrinter.cpp)
