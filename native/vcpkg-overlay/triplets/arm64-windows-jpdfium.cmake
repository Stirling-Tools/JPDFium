# CI publishes release natives only; skip the debug configuration.
set(VCPKG_BUILD_TYPE release)

set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

if(PORT STREQUAL "icu" OR PORT STREQUAL "dav1d")
    set(VCPKG_LIBRARY_LINKAGE dynamic)
endif()
