# CI release-only overlay of vcpkg's built-in arm64-osx triplet.
# CI builds only RelWithDebInfo/Release, so skipping Debug builds cuts
# cold vcpkg build times and binary cache sizes roughly in half.
set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

set(VCPKG_CMAKE_SYSTEM_NAME Darwin)
set(VCPKG_OSX_ARCHITECTURES arm64)
set(VCPKG_BUILD_TYPE release)
