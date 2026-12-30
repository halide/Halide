# CI release-only overlay of vcpkg's built-in x86-windows triplet.
# CI builds only RelWithDebInfo/Release, so skipping Debug builds cuts
# cold vcpkg build times and binary cache sizes roughly in half.
set(VCPKG_TARGET_ARCHITECTURE x86)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)

set(VCPKG_BUILD_TYPE release)
