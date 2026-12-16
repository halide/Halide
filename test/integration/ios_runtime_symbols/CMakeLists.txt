cmake_minimum_required(VERSION 3.28)
project(ios_runtime_symbols LANGUAGES C CXX)

find_package(Halide REQUIRED COMPONENTS JIT)

# consumer.cpp is compiled against each archive per Apple SDK by run.py.
add_custom_target(runtime_archives ALL)
foreach (base IN ITEMS arm-64-ios arm-64-ios-simulator x86-64-ios-simulator)
    foreach (backend IN ITEMS "" "-metal")
        set(target "${base}${backend}")
        add_halide_runtime("${target}" TARGETS "${target}")
        add_dependencies(runtime_archives "${target}")
    endforeach ()
endforeach ()
