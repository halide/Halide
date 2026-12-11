# Toolchain for cross-compiling to Linux-riscv64 from a Linux host.

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR riscv64)

if (NOT DEFINED CMAKE_C_COMPILER)
    set(CMAKE_C_COMPILER riscv64-linux-gnu-gcc)
endif ()
if (NOT DEFINED CMAKE_CXX_COMPILER)
    set(CMAKE_CXX_COMPILER riscv64-linux-gnu-g++)
endif ()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

find_program(QEMU_RISCV64 qemu-riscv64)
if (QEMU_RISCV64 AND EXISTS "/usr/riscv64-linux-gnu")
    # vlen must match the vector_bits in Halide_TARGET.
    set(CMAKE_CROSSCOMPILING_EMULATOR ${QEMU_RISCV64} -cpu max,vlen=128 -L /usr/riscv64-linux-gnu)
endif ()
