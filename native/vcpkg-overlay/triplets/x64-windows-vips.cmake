# Windows vips prebuild: match the pinned release's vcpkg x64-windows
# (dynamic CRT + dynamic libraries), but skip debug builds.
set(VCPKG_BUILD_TYPE release)
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)
