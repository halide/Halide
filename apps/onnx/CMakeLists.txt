cmake_minimum_required(VERSION 3.28)
project(onnx_app)
add_custom_target(onnx)

enable_testing()

# Set up language settings
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(Protobuf CONFIG)
if (NOT Protobuf_FOUND)
    message(WARNING "Could NOT find Protobuf")
    return()
endif ()

find_package(ONNX CONFIG)
if (NOT ONNX_FOUND)
    message(WARNING "Could NOT find ONNX package config")
    return()
endif ()
message(STATUS "Found ONNX: ${ONNX_DIR} (found version \"${ONNX_VERSION}\")")

find_package(Halide REQUIRED)

find_path(ONNX_INCLUDE_DIR onnx/onnx_pb.h)
if (NOT ONNX_INCLUDE_DIR)
    message(WARNING "Could NOT find ONNX headers")
    return()
endif ()
set(ONNX_PROTO_FILE "${ONNX_INCLUDE_DIR}/onnx/onnx-ml.proto")

# Add library that converts ONNX models to Halide operators
add_library(oclib STATIC)
add_library(onnx_app::oclib ALIAS oclib)

target_sources(oclib PRIVATE onnx_converter.cc)
target_include_directories(oclib PUBLIC "${ONNX_INCLUDE_DIR}")
target_link_libraries(oclib PUBLIC Halide::Halide ONNX::onnx_proto)
target_compile_definitions(oclib PUBLIC GOOGLE_PROTOBUF_NO_RTTI)

# Add test for the onnx converter library (oclib)
add_executable(onnx_converter_test onnx_converter_test.cc)
target_link_libraries(onnx_converter_test PRIVATE onnx_app::oclib)

add_test(NAME onnx_converter_test COMMAND onnx_converter_test)

# Generator
add_halide_generator(
    onnx_converter.generator
    SOURCES onnx_converter_generator.cc
    LINK_LIBRARIES onnx_app::oclib
)

# Generate test onnx model
add_custom_command(
    OUTPUT test_model.onnx
    COMMAND
        protobuf::protoc
        --encode=onnx.ModelProto
        "--proto_path=${ONNX_INCLUDE_DIR}"
        "$<SHELL_PATH:${ONNX_PROTO_FILE}>"
        < "$<SHELL_PATH:${CMAKE_CURRENT_SOURCE_DIR}/test_model_proto.txt>"
        > test_model.onnx
    DEPENDS protobuf::protoc ${ONNX_PROTO_FILE}
    COMMENT "Generating test ONNX model from proto content"
    MAIN_DEPENDENCY ${CMAKE_CURRENT_SOURCE_DIR}/test_model_proto.txt
    VERBATIM
)

# Generate static library using halide generator for test onnx model
add_halide_library(
    test_model
    FROM onnx_converter.generator
    GENERATOR onnx_model_generator
    PARAMS model_file_path=${CMAKE_CURRENT_BINARY_DIR}/test_model.onnx
    DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/test_model.onnx
    AUTOSCHEDULER Halide::Adams2019
)

# Test the generated static library
add_executable(onnx_converter_generator_test onnx_converter_generator_test.cc)
target_link_libraries(onnx_converter_generator_test PRIVATE Halide::Runtime test_model)
add_dependencies(onnx onnx_converter_test onnx_converter_generator_test)

add_test(NAME onnx_converter_generator_test COMMAND onnx_converter_generator_test)

# Python bindings to convert onnx models to Halide model
find_package(Python 3.12 COMPONENTS Interpreter Development.Module Development.SABIModule)
if (NOT Python_FOUND)
    message(WARNING "Could NOT find Python")
    return()
endif ()
if (NOT Python_INTERPRETER_ID STREQUAL "Python" OR Python_SOABI MATCHES "(cpython-|cp)[0-9]+t")
    message(WARNING "ONNX bindings require regular (GIL-enabled) CPython 3.12 or newer.")
    return()
endif ()

# Normalize to forward slashes before passing to find_package. vcpkg overrides
# find_package with a macro that stores ${ARGN} in a double-quoted string; if
# the path contains a backslash followed by a letter (e.g. \build_bot -> \b),
# CMake treats it as an escape sequence and errors (CMP0010). file(TO_CMAKE_PATH)
# converts native separators to forward slashes, sidestepping the issue on all
# CMake versions.
file(TO_CMAKE_PATH "${Python_SITEARCH}" Python_SITEARCH)
find_package(nanobind CONFIG HINTS "${Python_SITEARCH}/nanobind/cmake")
if (NOT nanobind_FOUND OR nanobind_VERSION VERSION_LESS 2.11)
    message(WARNING "Could NOT find nanobind 2.11 or newer")
    return()
endif ()

nanobind_add_module(
    model_cpp
    STABLE_ABI
    NB_SUPPRESS_WARNINGS model.cpp benchmarking_utils.h common_types.h denormal_disabler.h
)
target_link_libraries(model_cpp PRIVATE Halide::Halide onnx_app::oclib)
if (WIN32)
    # Python 3.8+ on Windows does not search PATH when loading .pyd extensions;
    # place runtime DLLs (notably Halide.dll) next to model_cpp.pyd.
    add_custom_command(
        TARGET model_cpp
        POST_BUILD
        COMMAND
            "$<$<BOOL:$<TARGET_RUNTIME_DLLS:model_cpp>>:${CMAKE_COMMAND};-E;copy_if_different;$<TARGET_RUNTIME_DLLS:model_cpp>;$<TARGET_FILE_DIR:model_cpp>>"
        COMMAND_EXPAND_LISTS VERBATIM
    )
endif ()
add_dependencies(onnx model_cpp)

add_test(
    NAME model_test
    COMMAND ${Python_EXECUTABLE} -m unittest ${CMAKE_CURRENT_SOURCE_DIR}/model_test.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
add_test(
    NAME halide_as_onnx_backend_test
    COMMAND
        ${Python_EXECUTABLE} -m unittest ${CMAKE_CURRENT_SOURCE_DIR}/halide_as_onnx_backend_test.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(
    halide_as_onnx_backend_test model_test
    PROPERTIES
    PASS_REGULAR_EXPRESSION "OK"
    ENVIRONMENT
        "PYTHONPATH=$<TARGET_FILE_DIR:model_cpp>;MODEL_AUTOSCHEDULER=$<TARGET_FILE:Halide::Adams2019>"
    TIMEOUT 300  # 5 minutes
)
