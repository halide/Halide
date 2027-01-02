tests(
    GROUPS warning target_from_environment
    SOURCES require_const_false.cpp sliding_vectors.cpp unscheduled_update_def.cpp
)
set(WARNING_TESTS ${TEST_NAMES})

# See doc/Testing.md for the meaning of these groups.
tests(GROUPS warning gpu target_from_environment SOURCES metal_assertion_in_kernel.cpp)
list(APPEND WARNING_TESTS ${TEST_NAMES})

tests(
    GROUPS warning
    SOURCES
    emulated_float16.cpp
    hidden_pure_definition.cpp
    precompute_float_cross_compile.cpp
    unsupported_vectorization_sve.cpp
)
list(APPEND WARNING_TESTS ${TEST_NAMES})

# Don't look for "Success!" in warning tests, look for "Warning:" instead.
set_tests_properties(${WARNING_TESTS} PROPERTIES PASS_REGULAR_EXPRESSION "Warning:")
