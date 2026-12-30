# CI release-only overlay of vcpkg's built-in x64-windows triplet.
# CI builds only RelWithDebInfo/Release, so skipping Debug builds cuts
# cold vcpkg build times and binary cache sizes roughly in half.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)

# Build zlib statically so Halide.dll has no runtime dependency on zlib1.dll
# when vcpkg's FindZLIB wrapper resolves zlib for LLVM.
if (PORT STREQUAL "zlib")
    set(VCPKG_LIBRARY_LINKAGE static)
endif ()

set(VCPKG_BUILD_TYPE release)
