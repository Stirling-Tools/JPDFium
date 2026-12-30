cmake_minimum_required(VERSION 3.20)
project(jpdfium-native CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# NOTE: CMAKE_CXX_EXTENSIONS is left ON (default, -std=gnu++23) so the real
# (JPDFIUM_USE_PDFIUM) build keeps access to POSIX helpers like strdup that
# the bridge sources use liberally. Strict -std=c++23 hides those on glibc.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)  # bridge has no C++20 modules; skip the scan
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_COMPILE_WARNING_AS_ERROR ON)

option(ENABLE_CLANG_TIDY "Run clang-tidy during build" OFF)
if(ENABLE_CLANG_TIDY)
  find_program(CLANG_TIDY_EXE NAMES clang-tidy REQUIRED)
  set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
endif()

# Sanitizer support (dev/CI builds). Usage:
#   cmake -DJPDFIUM_SANITIZE=address,undefined
# Applies -fsanitize=<san> + -fno-omit-frame-pointer to all native targets
# (stub and real bridge). thread is also supported for TSan runs.
# Run under the JVM (local only) as:
#   LD_PRELOAD=$(gcc -print-file-name=libasan.so) \
#   ASAN_OPTIONS=handle_segv=0 java --enable-native-access=ALL-UNNAMED ...
# handle_segv=0 keeps ASan from fighting HotSpot's SIGSEGV use; the ASan DSO
# must preload first and match the build compiler.
option(JPDFIUM_SANITIZE "Comma-separated sanitizers (address,undefined,thread)" "")
if(JPDFIUM_SANITIZE AND NOT MSVC)
  string(REPLACE "," ";" JPDFIUM_SANITIZERS "${JPDFIUM_SANITIZE}")
  set(_jpdfium_san_flags "")
  foreach(_san IN LISTS JPDFIUM_SANITIZERS)
    if(NOT _san STREQUAL "")
      list(APPEND _jpdfium_san_flags "-fsanitize=${_san}")
    endif()
  endforeach()
  if(_jpdfium_san_flags)
    # Fuzz builds: make UBSan fatal at compile time too. Recover mode prints
    # the report and continues with exit 0.
    if(JPDFIUM_BUILD_FUZZERS AND "undefined" IN_LIST JPDFIUM_SANITIZERS)
      list(APPEND _jpdfium_san_flags "-fno-sanitize-recover=undefined")
    endif()
    add_compile_options(${_jpdfium_san_flags} -fno-omit-frame-pointer)
    add_link_options(${_jpdfium_san_flags})
    # Shared sanitizer runtime for SHARED libs loaded into an uninstrumented
    # host (java): applied per shared target below, never globally. A global
    # flag would also hit executables (fuzzer, smoke) where the static runtime
    # must stay first. Skipped entirely for fuzzer builds: the fully
    # instrumented fuzzer executable and the bridge must share one static
    # runtime, mixing static and shared ASan runtimes aborts at startup.
    # GCC spells it -shared-libasan, Clang -shared-libsan.
    if("address" IN_LIST JPDFIUM_SANITIZERS
        AND NOT CMAKE_SYSTEM_NAME STREQUAL "Windows"
        AND NOT JPDFIUM_BUILD_FUZZERS)
      if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        set(_jpdfium_shared_san_flag "-shared-libsan")
      else()
        set(_jpdfium_shared_san_flag "-shared-libasan")
      endif()
    else()
      unset(_jpdfium_shared_san_flag)
      unset(_jpdfium_shared_san_flag CACHE)
    endif()
    message(STATUS "Sanitizers enabled: ${JPDFIUM_SANITIZE}")
  endif()
endif()

# Native smoke tests (CTest). Exercises the bridge end-to-end without the
# JVM: doc open -> page count -> page open -> render -> free -> close.
option(JPDFIUM_BUILD_TESTS "Build native smoke tests (CTest)" ON)

# libFuzzer harness for the bridge's untrusted-input boundary
# (doc_open_bytes / render / text / save). Requires Clang.
option(JPDFIUM_BUILD_FUZZERS "Build libFuzzer fuzz targets" OFF)

# Platform detection
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(JPDFIUM_OS "linux")
elseif(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    set(JPDFIUM_OS "freebsd")
elseif(CMAKE_SYSTEM_NAME STREQUAL "OpenBSD")
    set(JPDFIUM_OS "openbsd")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(JPDFIUM_OS "darwin")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(JPDFIUM_OS "windows")
else()
    message(WARNING "Unknown OS: ${CMAKE_SYSTEM_NAME}, defaulting to linux")
    set(JPDFIUM_OS "linux")
endif()

if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID MATCHES "ARM64|arm64" OR CMAKE_GENERATOR_PLATFORM MATCHES "ARM64|arm64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
    set(JPDFIUM_ARCH "arm64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64" OR CMAKE_CXX_COMPILER_ARCHITECTURE_ID MATCHES "x64|X64" OR CMAKE_GENERATOR_PLATFORM MATCHES "x64|X64")
    set(JPDFIUM_ARCH "x64")
else()
    message(WARNING "Unknown arch: ${CMAKE_SYSTEM_PROCESSOR}, defaulting to x64")
    set(JPDFIUM_ARCH "x64")
endif()

if(DEFINED JPDFIUM_TARGET_PLATFORM AND NOT JPDFIUM_TARGET_PLATFORM STREQUAL "")
    set(JPDFIUM_PLATFORM "${JPDFIUM_TARGET_PLATFORM}")
else()
    set(JPDFIUM_PLATFORM "${JPDFIUM_OS}-${JPDFIUM_ARCH}")
endif()
message(STATUS "JPDFium target platform: ${JPDFIUM_PLATFORM}")

set(NATIVES_RESOURCES
    ${CMAKE_SOURCE_DIR}/../jpdfium-natives/jpdfium-natives-${JPDFIUM_PLATFORM}/src/main/resources/natives/${JPDFIUM_PLATFORM})

# Library output naming
if(JPDFIUM_OS STREQUAL "windows")
    set(JPDFIUM_LIB_NAME "jpdfium")
    set(JPDFIUM_LIB_EXTENSION ".dll")
elseif(JPDFIUM_OS STREQUAL "darwin")
    set(JPDFIUM_LIB_NAME "libjpdfium")
    set(JPDFIUM_LIB_EXTENSION ".dylib")
else()
    set(JPDFIUM_LIB_NAME "libjpdfium")
    set(JPDFIUM_LIB_EXTENSION ".so")
endif()

# Off by default - stub is used for Java-layer unit tests.
# To use real PDFium:
#   cmake -DJPDFIUM_USE_PDFIUM=ON -DPDFIUM_DIR=/path/to/pdfium-linux-x64 ..
option(JPDFIUM_USE_PDFIUM "Build against real PDFium (requires PDFIUM_DIR)" OFF)

# Stub library (always built for testing).
# jpdfium_stub.cpp contains inline stubs for every jpdfium_rust_* function
# (they return JPDFIUM_ERR_NATIVE so unit tests run without PDFium/Rust).
add_library(jpdfium_stub SHARED bridge/src/jpdfium_stub.cpp)
target_include_directories(jpdfium_stub PUBLIC bridge/include)
if(MSVC)
    target_compile_options(jpdfium_stub PRIVATE /W4 /WX)
else()
    target_compile_options(jpdfium_stub PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
set_target_properties(jpdfium_stub PROPERTIES
    OUTPUT_NAME "jpdfium_stub"
    POSITION_INDEPENDENT_CODE ON)
if(DEFINED _jpdfium_shared_san_flag)
  target_link_options(jpdfium_stub PRIVATE ${_jpdfium_shared_san_flag})
endif()


if(JPDFIUM_USE_PDFIUM)
    if(NOT DEFINED PDFIUM_DIR)
        message(FATAL_ERROR "PDFIUM_DIR must point to a pdfium-binaries extraction, e.g. /opt/pdfium")
    endif()

    # Typical bblanchon/pdfium-binaries layout:
    #   $PDFIUM_DIR/include/   - public headers
    #   $PDFIUM_DIR/lib/       - libpdfium.a (or libpdfium.so)
    set(PDFIUM_INCLUDE_DIR "${PDFIUM_DIR}/include")
    set(PDFIUM_LIB_DIR     "${PDFIUM_DIR}/lib")

    # Detect which prebuild variant we're consuming. setup-pdfium.sh's two
    # modes drop different artifacts here:
    #   component mode: libpdfium.{so,dylib} + sibling component .sos
    #                   (Linux/macOS) / pdfium.dll + sibling .dlls (Windows)
    #   static mode:    libpdfium.a (POSIX) / pdfium.lib (Windows) - a
    #                   single archive with PDFium + every bundled dep.
    #
    # We probe for the static archive first; if found, force whole-archive
    # linking so all the FPDF/EPDF symbols (and the bundled-dep code the
    # bridge transitively pulls) survive into the final libjpdfium.so.
    set(PDFIUM_STATIC_LIB "")
    if(WIN32)
        if(EXISTS "${PDFIUM_LIB_DIR}/pdfium.lib")
            set(PDFIUM_STATIC_LIB "${PDFIUM_LIB_DIR}/pdfium.lib")
        elseif(EXISTS "${PDFIUM_LIB_DIR}/embedpdf.lib")
            set(PDFIUM_STATIC_LIB "${PDFIUM_LIB_DIR}/embedpdf.lib")
        endif()
    else()
        if(EXISTS "${PDFIUM_LIB_DIR}/libpdfium.a")
            set(PDFIUM_STATIC_LIB "${PDFIUM_LIB_DIR}/libpdfium.a")
        elseif(EXISTS "${PDFIUM_LIB_DIR}/libembedpdf.a")
            set(PDFIUM_STATIC_LIB "${PDFIUM_LIB_DIR}/libembedpdf.a")
        endif()
    endif()

    if(PDFIUM_STATIC_LIB)
        set(PDFIUM_LINK_MODE "static")
        set(PDFIUM_LIB "${PDFIUM_STATIC_LIB}")
        message(STATUS "PDFium link mode: static (${PDFIUM_LIB})")
        file(STRINGS "${PDFIUM_LIB}" _jpdfium_pdfium_icu_init REGEX "u_init_[0-9]+" LIMIT_COUNT 1)
        string(REGEX MATCH "u_init_([0-9]+)" _jpdfium_pdfium_icu_init "${_jpdfium_pdfium_icu_init}")
        set(PDFIUM_ICU_MAJOR "${CMAKE_MATCH_1}")
        unset(_jpdfium_pdfium_icu_init)
    else()
        find_library(PDFIUM_LIB
            NAMES pdfium embedpdf
            PATHS "${PDFIUM_LIB_DIR}"
            NO_DEFAULT_PATH
            # FreeBSD cross builds set CMAKE_FIND_ROOT_PATH to the target
            # sysroot; without this the prebuilt PDFium directory is searched
            # as <sysroot>/<host path> and never found.
            NO_CMAKE_FIND_ROOT_PATH)
        if(NOT PDFIUM_LIB)
            message(FATAL_ERROR "Could not find libpdfium in ${PDFIUM_LIB_DIR}")
        endif()
        set(PDFIUM_LINK_MODE "component")
        message(STATUS "PDFium link mode: component (${PDFIUM_LIB})")
    endif()

    if(PDFIUM_LINK_MODE STREQUAL "static")
        set(_jpdfium_single_default ON)
    else()
        set(_jpdfium_single_default OFF)
    endif()
    option(JPDFIUM_SINGLE_LIBRARY
        "Link PDFium and every third-party dependency into one bridge library"
        ${_jpdfium_single_default})
    if(JPDFIUM_SINGLE_LIBRARY AND NOT PDFIUM_LINK_MODE STREQUAL "static")
        message(FATAL_ERROR "JPDFIUM_SINGLE_LIBRARY needs the static PDFium prebuild (JPDFIUM_BUILD_MODE=static)")
    endif()
    if(DEFINED JPDFIUM_SINGLE_LIBRARY_LAST AND
       NOT "${JPDFIUM_SINGLE_LIBRARY_LAST}" STREQUAL "${JPDFIUM_SINGLE_LIBRARY}")
        # pkg-config and find_library cache paths from the previous mode. They
        # point at shared libraries that a single-library build must not link.
        get_cmake_property(_jpdfium_cache_vars CACHE_VARIABLES)
        foreach(_jpdfium_var IN LISTS _jpdfium_cache_vars)
            if(_jpdfium_var MATCHES "^pkgcfg_" OR _jpdfium_var MATCHES "^JPDFIUM_QPDF_DEP_")
                unset(${_jpdfium_var} CACHE)
            endif()
        endforeach()
        unset(TURBOJPEG_LIB CACHE)
        unset(JPDFIUM_TURBOJPEG_STATIC CACHE)
        unset(JPEG_LIBRARY CACHE)
        unset(JPEG_LIBRARIES CACHE)
        unset(JPEG_LIBRARY_RELEASE CACHE)
        unset(JPEG_LIBRARY_DEBUG CACHE)
    endif()
    set(JPDFIUM_SINGLE_LIBRARY_LAST "${JPDFIUM_SINGLE_LIBRARY}" CACHE INTERNAL
        "Linkage mode used for the cached dependency paths")
    if(JPDFIUM_SINGLE_LIBRARY)
        if(NOT PDFIUM_ICU_MAJOR)
            message(FATAL_ERROR "Could not read the ICU major version from ${PDFIUM_LIB}")
        endif()
        set(_jpdfium_icu_data_default
            "${CMAKE_SOURCE_DIR}/dist/icu-data/icudt${PDFIUM_ICU_MAJOR}l.dat")
        set(JPDFIUM_ICU_DATA "${_jpdfium_icu_data_default}"
            CACHE FILEPATH "Trimmed ICU common data embedded into the single bridge library")
        get_filename_component(_jpdfium_icu_data_name "${JPDFIUM_ICU_DATA}" NAME)
        if(NOT _jpdfium_icu_data_name STREQUAL "icudt${PDFIUM_ICU_MAJOR}l.dat")
            # A previous PDFium ICU major leaves a stale cache entry. The data
            # must match the library we link, so replace it with this major's
            # default instead of embedding incompatible tables.
            set(JPDFIUM_ICU_DATA "${_jpdfium_icu_data_default}"
                CACHE FILEPATH "Trimmed ICU common data embedded into the single bridge library"
                FORCE)
        endif()
        if(NOT EXISTS "${JPDFIUM_ICU_DATA}")
            message(FATAL_ERROR "Trimmed ICU ${PDFIUM_ICU_MAJOR} data not found at ${JPDFIUM_ICU_DATA}")
        endif()
        if(MSVC)
            set(CMAKE_FIND_LIBRARY_SUFFIXES .lib)
        else()
            set(CMAKE_FIND_LIBRARY_SUFFIXES .a)
        endif()
        message(STATUS "Single library: PDFium ICU ${PDFIUM_ICU_MAJOR}, data ${JPDFIUM_ICU_DATA}")
    endif()

    if(MSVC)
        # Both the static PDFium archive and the vcpkg jpdfium triplet build
        # static vcpkg archives against the static CRT (/MT). Match it in the
        # bridge for component builds too so snapshot/publish jobs link cleanly.
        set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
    endif()

    add_library(jpdfium SHARED
        bridge/src/jpdfium_document.cpp
        bridge/src/jpdfium_render.cpp
        bridge/src/jpdfium_text.cpp
        bridge/src/jpdfium_redact.cpp bridge/src/jpdfium_redact_audit.cpp bridge/src/jpdfium_redact_fission.cpp bridge/src/jpdfium_redact_fonts.cpp bridge/src/jpdfium_redact_image.cpp bridge/src/jpdfium_redact_pattern.cpp bridge/src/jpdfium_redact_text.cpp
        bridge/src/jpdfium_advanced.cpp
        bridge/src/jpdfium_image.cpp
        bridge/src/jpdfium_color.cpp
        bridge/src/jpdfium_pdfx.cpp
        bridge/src/jpdfium_repair.cpp
        bridge/src/jpdfium_qpdf.cpp
        bridge/src/jpdfium_qpdf_sanitize.cpp
        bridge/src/jpdfium_sanitize.cpp
        bridge/src/jpdfium_brotli.cpp
        bridge/src/jpdfium_pdfio.cpp
        bridge/src/jpdfium_lcms.cpp
        bridge/src/jpdfium_openjpeg.cpp
        bridge/src/jpdfium_signature.cpp)
    target_include_directories(jpdfium
        PUBLIC  bridge/include
        PRIVATE "${PDFIUM_INCLUDE_DIR}"
                "${CMAKE_CURRENT_SOURCE_DIR}/vendor/xxhash")
    # Warnings-as-errors: the redaction engine is a security boundary - every
    # warning is a potential UB/leak. -Wno-ignored-qualifiers stays (harmless
    # const-qualifier noise from the qpdf headers).
    if(MSVC)
        target_compile_options(jpdfium PRIVATE /W4 /WX)
    else()
        target_compile_options(jpdfium PRIVATE -Wall -Wextra -Wpedantic -Werror
                               -Wno-ignored-qualifiers)
    endif()
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT APPLE)
        target_compile_options(jpdfium PRIVATE -fno-gnu-unique)
    endif()

    # The third-party static archives are already compiled, so this shrinks
    # the bridge + embedded ICU blob without touching upstream optimization.
    # Measured ~1.6% smaller darwin-arm64 dylib with clang -Oz vs -O3.
    if(MSVC)
        target_compile_options(jpdfium PRIVATE "$<$<CONFIG:Release>:/O1>")
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(jpdfium PRIVATE "$<$<CONFIG:Release>:-Oz>")
    else()
        target_compile_options(jpdfium PRIVATE "$<$<CONFIG:Release>:-Os>")
    endif()

    # Size/perf: only JPDFIUM_EXPORT symbols leave the bridge, and the linker
    # may drop bridge and static-dependency code the JVM never calls. PDFium's
    # FPDF_* exports keep default visibility so the FFM bindings resolve them.
    if(MSVC)
        target_compile_options(jpdfium PRIVATE /Gy /Gw)
        target_link_options(jpdfium PRIVATE /OPT:REF /OPT:ICF)
    else()
        target_compile_options(jpdfium PRIVATE -fvisibility=hidden
                               -ffunction-sections -fdata-sections)
        if(APPLE)
            target_link_options(jpdfium PRIVATE "-Wl,-dead_strip" "-Wl,-x")
        else()
            target_link_options(jpdfium PRIVATE "-Wl,--gc-sections" "-Wl,--as-needed")
        endif()
    endif()
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _jpdfium_ipo_ok OUTPUT _jpdfium_ipo_msg)
    if(_jpdfium_ipo_ok AND CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT _jpdfium_san_flags)
        set_property(TARGET jpdfium PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        # CMake selects thin LTO on Clang; full LTO let the linker drop
        # another ~50 KB from the bridge-only bitcode (measured locally).
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(jpdfium PRIVATE "$<$<CONFIG:Release>:-flto=full>")
            target_link_options(jpdfium PRIVATE "$<$<CONFIG:Release>:-flto=full>")
        endif()
    endif()

    if(PDFIUM_LINK_MODE STREQUAL "static")
        # Whole-archive: pull every symbol from libpdfium.a (FPDF/EPDF exports
        # plus the bundled deps' code paths used transitively) into the final
        # libjpdfium.so. Without --whole-archive the linker would dead-strip
        # any pdfium-internal symbol not directly referenced by the bridge,
        # including FPDF_* exports the JVM resolves via dlsym at runtime.
        if(APPLE)
            target_link_options(jpdfium PRIVATE "-Wl,-force_load,${PDFIUM_LIB}"
                "-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/bridge/jpdfium.exports")
            set_property(TARGET jpdfium APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/bridge/jpdfium.exports")
        elseif(MSVC)
            target_link_options(jpdfium PRIVATE "/WHOLEARCHIVE:${PDFIUM_LIB}")
            # The static archive carries PE imports from Chromium's Windows SDK
            # link line that pdfium.dll used to resolve itself.
            target_link_libraries(jpdfium PRIVATE "${PDFIUM_LIB}" winmm fontsub)
        else()
            # On Linux, force the LLVM linker (lld) when consuming a PDFium
            # static archive built by Chromium's bundled clang. GNU binutils
            # ld 2.42 rejects the bundled-clang .eh_frame sections with
            # "error in libpdfium.a(*.o)(.eh_frame); no .eh_frame_hdr table"
            # plus "unknown architecture of input file is incompatible with
            # i386:x86-64 output" on strerror.o / errorcode.o / safe_strerror.o
            # / pngerror.o / jerror.o. lld parses the chromium-flavored object
            # format correctly. apt-install lld on the runner side.
            target_link_options(jpdfium PRIVATE "-fuse-ld=lld")
            target_link_options(jpdfium PRIVATE
                "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/bridge/jpdfium.map"
                "-Wl,--icf=safe"
                "-Wl,--whole-archive" "${PDFIUM_LIB}" "-Wl,--no-whole-archive")
            set_property(TARGET jpdfium APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/bridge/jpdfium.map")
        endif()
        # PDFium static archives reference platform libs that we'd otherwise
        # get transitively via libpdfium.so's NEEDED entries.
        if(UNIX AND NOT APPLE)
            target_link_libraries(jpdfium PRIVATE pthread ${CMAKE_DL_LIBS} m)
            if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
                execute_process(
                    COMMAND ${CMAKE_CXX_COMPILER} --rtlib=compiler-rt --print-libgcc-file-name
                    OUTPUT_VARIABLE _jpdfium_clang_builtins
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
                if(_jpdfium_clang_builtins AND EXISTS "${_jpdfium_clang_builtins}")
                    target_link_options(jpdfium PRIVATE "--rtlib=compiler-rt" "--unwindlib=libgcc")
                endif()
            endif()
        endif()
        if(APPLE)
            target_link_libraries(jpdfium PRIVATE "-framework CoreFoundation"
                                                  "-framework CoreGraphics"
                                                  "-framework CoreText"
                                                  "-framework AppKit")
        endif()
    else()
        target_link_libraries(jpdfium PRIVATE "${PDFIUM_LIB}")
    endif()

    # Optional TurboJPEG: powers the FULL flatten DCT embed. Without it the
    # bridge falls back to the raw bitmap embed.
    find_path(TURBOJPEG_INCLUDE turbojpeg.h HINTS /opt/homebrew/include /usr/local/include)
    find_library(TURBOJPEG_LIB NAMES turbojpeg libturbojpeg)
    set(_jpdfium_turbojpeg_archive "${TURBOJPEG_LIB}")
    if(JPDFIUM_SINGLE_LIBRARY)
        # Reuse of a component build directory leaves TURBOJPEG_LIB pointing
        # at the shared library. Discover the static archive under a separate
        # cache key so this configuration links only static code.
        find_library(JPDFIUM_TURBOJPEG_STATIC NAMES turbojpeg libturbojpeg)
        set(_jpdfium_turbojpeg_archive "${JPDFIUM_TURBOJPEG_STATIC}")
    endif()
    if(TURBOJPEG_INCLUDE AND _jpdfium_turbojpeg_archive)
        target_include_directories(jpdfium PRIVATE "${TURBOJPEG_INCLUDE}")
        target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_TURBOJPEG=1)
        if(NOT JPDFIUM_SINGLE_LIBRARY)
            target_link_libraries(jpdfium PRIVATE "${_jpdfium_turbojpeg_archive}")
        endif()
        if(WIN32 AND VCPKG_TARGET_TRIPLET MATCHES "-jpdfium$")
            find_library(SPNG_LIB NAMES spng_static spng libspng REQUIRED)
            target_link_libraries(jpdfium PRIVATE "${SPNG_LIB}")
        endif()
    endif()

    find_program(CARGO_CMD cargo)
    if(NOT CARGO_CMD)
        message(FATAL_ERROR
            "cargo not found. Rust is required to build JPDFium.\n"
            "Install Rust: curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh\n"
            "or run: bash native/build-rust.sh")
    endif()

    # Build the Rust static library. If the staticlib already exists, skip
    # the build (build-real.sh runs cargo build --release before invoking
    # cmake). Cargo's output name differs by toolchain: GNU-style targets
    # produce libjpdfium_rust.a, MSVC produces jpdfium_rust.lib.
    if(MSVC)
        set(RUST_LIB "${CMAKE_SOURCE_DIR}/rust/target/release/jpdfium_rust.lib")
    else()
        set(RUST_LIB "${CMAKE_SOURCE_DIR}/rust/target/release/libjpdfium_rust.a")
    endif()
    if(NOT EXISTS "${RUST_LIB}")
        message(STATUS "Building Rust static library...")
        # Use the project wrapper, not the bare cargo found above. The wrapper
        # validates cargo (OSS-Fuzz images ship a broken /usr/local/bin/cargo
        # shim), installs the pinned toolchain if needed, and handles cross
        # targets. Calling cargo directly made the ClusterFuzzLite build fail
        # before it could recover.
        execute_process(
            COMMAND bash "${CMAKE_SOURCE_DIR}/build-rust.sh"
            RESULT_VARIABLE RUST_BUILD_RESULT)
        if(NOT RUST_BUILD_RESULT EQUAL 0)
            message(FATAL_ERROR
                "Rust build failed (exit code ${RUST_BUILD_RESULT}).\n"
                "Run manually: bash native/build-rust.sh")
        endif()
    endif()

    # Link the static library with whole-archive semantics so Rust #[no_mangle]
    # symbols are preserved (they are called from Java/FFM, not from C++ code).
    # GNU ld and lld use --whole-archive/--no-whole-archive bracketing; Apple's
    # ld64 uses -force_load <path> (no bracketing - applies per-archive); MSVC
    # link.exe uses /WHOLEARCHIVE:<file>.
    if(APPLE)
        target_link_libraries(jpdfium PRIVATE
            -Wl,-force_load,"${RUST_LIB}")
    elseif(MSVC)
        # target_link_libraries treats /WHOLEARCHIVE: as a path and CMake
        # mangles it into a file lookup. target_link_options passes raw
        # flags to link.exe - use that instead and link the .lib normally.
        # /FORCE:MULTIPLE silences LNK2005 for duplicate import descriptors:
        # Rust's staticlib bundles its own kernel32/bcryptprimitives import
        # stubs, and MSVC's auto-link adds them too. Both copies are
        # functionally identical metadata; the linker just needs permission
        # to keep one. (CRT MSVCRT also collides, which is unavoidable when
        # Rust ships its own runtime alongside the MSVC runtime.)
        target_link_libraries(jpdfium PRIVATE "${RUST_LIB}")
        target_link_options(jpdfium PRIVATE
            "/WHOLEARCHIVE:${RUST_LIB}"
            "/FORCE:MULTIPLE"
            "/IGNORE:4006"
            "/IGNORE:4088")
        # Export the Rust-provided symbols from jpdfium.dll. Rust's
        # #[no_mangle] extern "C" definitions don't carry __declspec(dllexport),
        # so without a .def the import library would omit them and neither the
        # CTest native_smoke test nor the Java FFM bindings could resolve them.
        target_sources(jpdfium PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/bridge/jpdfium.def")
    else()
        target_link_libraries(jpdfium PRIVATE
            -Wl,--whole-archive "${RUST_LIB}" -Wl,--no-whole-archive)
    endif()
    # Rust staticlibs don't carry their own platform system-lib dependencies -
    # the consuming target has to supply them.
    if(JPDFIUM_OS STREQUAL "linux" OR JPDFIUM_OS STREQUAL "freebsd" OR JPDFIUM_OS STREQUAL "openbsd")
        target_link_libraries(jpdfium PRIVATE ${CMAKE_DL_LIBS} pthread m)
    elseif(APPLE)
        # CoreFoundation: iana-time-zone calls CFRelease / CFCopyTimeZone etc.
        # Security + SystemConfiguration: pulled by common TLS/network crates.
        find_library(COREFOUNDATION_FRAMEWORK CoreFoundation)
        find_library(SECURITY_FRAMEWORK Security)
        find_library(SYSTEMCONFIGURATION_FRAMEWORK SystemConfiguration)
        target_link_libraries(jpdfium PRIVATE
            ${COREFOUNDATION_FRAMEWORK}
            ${SECURITY_FRAMEWORK}
            ${SYSTEMCONFIGURATION_FRAMEWORK})
    elseif(WIN32)
        # Rust crates link these via #[link] / #pragma comment, but staticlibs
        # need them at the consumer level. ws2_32 (sockets), userenv (env vars),
        # bcrypt + ncrypt (crypto), advapi32 (registry), ntdll (low-level),
        # synchronization (WaitOnAddress/WakeByAddress* used by Rust's futex).
        target_link_libraries(jpdfium PRIVATE
            ws2_32 userenv bcrypt ncrypt advapi32 ntdll)
        # Rust's futex uses WaitOnAddress/WakeByAddress*, which live in the
        # synchronization import library on MSVC.
        if(MSVC)
            target_link_libraries(jpdfium PRIVATE synchronization)
        endif()
    endif()
    # The Rust archive is linked via -force_load/--whole-archive or
    # /WHOLEARCHIVE, which CMake does not treat as a file dependency. Without
    # this, changing the Rust code can leave a stale libjpdfium that still has
    # the previous staticlib baked in.
    set_property(TARGET jpdfium APPEND PROPERTY LINK_DEPENDS "${RUST_LIB}")
    target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_RUST)
    message(STATUS "Rust integration: lopdf + zopfli + oxipng + fast_image_resize")
    message(STATUS "  Rust lib: ${RUST_LIB}")

    # Native library dependencies (all required for full functionality)
    if(WIN32 AND NOT PKG_CONFIG_EXECUTABLE)
        find_program(PKG_CONFIG_EXECUTABLE NAMES pkgconf pkg-config pkg-config-lite
            HINTS
                "${CMAKE_PREFIX_PATH}/tools/pkgconf"
                "$ENV{VCPKG_INSTALLATION_ROOT}/installed/${VCPKG_TARGET_TRIPLET}/tools/pkgconf"
                "$ENV{VCPKG_INSTALLATION_ROOT}/installed/arm64-windows/tools/pkgconf"
                "$ENV{VCPKG_INSTALLATION_ROOT}/installed/x64-windows/tools/pkgconf"
                "C:/Strawberry/c/bin"
                "C:/ProgramData/chocolatey/bin"
        )
    endif()
    if(WIN32 AND VCPKG_TARGET_TRIPLET MATCHES "-jpdfium$")
        set(PKG_CONFIG_ARGN "--static" CACHE STRING "" FORCE)
    endif()
    find_package(PkgConfig REQUIRED)

    # PCRE2 - JIT-compiled regex for pattern matching. The redaction engine
    # runs on char32_t buffers (32-bit build); the advanced pattern APIs use
    # the 8-bit build. Both widths are required.
    pkg_check_modules(PCRE2_8 REQUIRED IMPORTED_TARGET libpcre2-8)
    target_link_libraries(jpdfium PRIVATE PkgConfig::PCRE2_8)
    pkg_check_modules(PCRE2_32 REQUIRED IMPORTED_TARGET libpcre2-32)
    target_link_libraries(jpdfium PRIVATE PkgConfig::PCRE2_32)
    target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_PCRE2)
    if(JPDFIUM_SINGLE_LIBRARY AND WIN32)
        target_compile_definitions(jpdfium PRIVATE PCRE2_STATIC)
    endif()

    # FreeType - font extraction, classification, width repair
    if(JPDFIUM_SINGLE_LIBRARY)
        pkg_check_modules(FREETYPE_HEADERS REQUIRED freetype2)
        target_include_directories(jpdfium PRIVATE ${FREETYPE_HEADERS_INCLUDE_DIRS})
    else()
        find_package(Freetype REQUIRED)
        target_link_libraries(jpdfium PRIVATE Freetype::Freetype)
    endif()
    target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_FREETYPE)

    # Shaping and subsetting are harfrust/skera in Rust. There is no system
    # HarfBuzz link. JPDFIUM_HAS_HARFBUZZ still gates the shaping call sites.
    target_compile_definitions(jpdfium PRIVATE
        JPDFIUM_HAS_HARFBUZZ JPDFIUM_HAS_RUST_HARFBUZZ)

    # ICU4C - Unicode normalization, BiDi, sentence segmentation. All of those
    # live in libicuuc: the bridge references u_init, u_setDataDirectory and the
    # ubidi_* entry points and nothing from libicui18n. Requesting the i18n
    # library only added a NEEDED entry, which macOS kept (ld64 keeps unused
    # dylibs) and the bundler then copied - about 2.6 MB per darwin bundle for
    # no symbols. Linux and Windows already dropped it; with lld and MSVC the
    # unused library never reaches the load commands.
    if(JPDFIUM_SINGLE_LIBRARY)
        pkg_check_modules(ICU REQUIRED icu-uc)
        string(REGEX MATCH "^[0-9]+" _jpdfium_icu_header_major "${ICU_VERSION}")
        if(NOT _jpdfium_icu_header_major STREQUAL PDFIUM_ICU_MAJOR)
            message(FATAL_ERROR
                "ICU headers are version ${ICU_VERSION} but PDFium bundles ICU ${PDFIUM_ICU_MAJOR}; "
                "point PKG_CONFIG_PATH at ICU ${PDFIUM_ICU_MAJOR} headers")
        endif()
        target_include_directories(jpdfium PRIVATE ${ICU_INCLUDE_DIRS})
        target_compile_definitions(jpdfium PRIVATE U_STATIC_IMPLEMENTATION JPDFIUM_EMBEDDED_ICU_DATA)
        set(_jpdfium_icu_data_cpp "${CMAKE_CURRENT_BINARY_DIR}/jpdfium_icu_data.cpp")
        add_custom_command(
            OUTPUT "${_jpdfium_icu_data_cpp}"
            COMMAND ${CMAKE_COMMAND}
                -DINPUT=${JPDFIUM_ICU_DATA}
                -DOUTPUT=${_jpdfium_icu_data_cpp}
                -P ${CMAKE_SOURCE_DIR}/cmake/embed-icu-data.cmake
            DEPENDS "${JPDFIUM_ICU_DATA}" "${CMAKE_SOURCE_DIR}/cmake/embed-icu-data.cmake"
            COMMENT "Embedding ICU data ${JPDFIUM_ICU_DATA}"
            VERBATIM)
        target_sources(jpdfium PRIVATE "${_jpdfium_icu_data_cpp}")
    else()
        pkg_check_modules(ICU REQUIRED IMPORTED_TARGET icu-uc)
        target_link_libraries(jpdfium PRIVATE PkgConfig::ICU)
    endif()
    target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_ICU)

    # qpdf - PDF structure manipulation, stream replacement
    pkg_check_modules(QPDF REQUIRED libqpdf)
    # qpdf's pkg-config Cflags inject -std=c++20, which appears AFTER
    # -std=gnu++23 on the compile line and silently downgrades the whole
    # target to C++20 (last -std= wins). Strip it and keep gnu++23.
    string(REGEX REPLACE "-std=[^ ;]+" "" QPDF_CFLAGS_OTHER "${QPDF_CFLAGS_OTHER}")
    target_include_directories(jpdfium PRIVATE ${QPDF_INCLUDE_DIRS})
    if(JPDFIUM_SINGLE_LIBRARY)
        if(APPLE)
            set(_jpdfium_system_libs c c++ m z iconv pthread)
        elseif(WIN32)
            # PDFium's static archive imports these Windows system DLLs
            # directly (winmm for timeGetTime, fontsub for
            # CreateFontPackage, etc.); component pdfium.dll hid them.
            set(_jpdfium_system_libs
                advapi32 bcrypt crypt32 fontsub gdi32 kernel32 ole32
                oleaut32 psapi secur32 shell32 shlwapi user32 userenv
                uuid version winmm winspool ws2_32)
        else()
            set(_jpdfium_system_libs c m dl rt pthread stdc++ gcc_s)
        endif()
        foreach(_jpdfium_qpdf_dep IN LISTS QPDF_STATIC_LIBRARIES)
            if(_jpdfium_qpdf_dep STREQUAL "jpeg")
                continue()
            endif()
            if(_jpdfium_qpdf_dep IN_LIST _jpdfium_system_libs)
                target_link_libraries(jpdfium PRIVATE ${_jpdfium_qpdf_dep})
                continue()
            endif()
            find_library(JPDFIUM_QPDF_DEP_${_jpdfium_qpdf_dep}
                NAMES ${_jpdfium_qpdf_dep} lib${_jpdfium_qpdf_dep}
                HINTS ${QPDF_STATIC_LIBRARY_DIRS})
            if(JPDFIUM_QPDF_DEP_${_jpdfium_qpdf_dep})
                target_link_libraries(jpdfium PRIVATE "${JPDFIUM_QPDF_DEP_${_jpdfium_qpdf_dep}}")
            else()
                message(FATAL_ERROR
                    "JPDFIUM_SINGLE_LIBRARY needs the static archive for qpdf dependency "
                    "'${_jpdfium_qpdf_dep}', but find_library found none")
            endif()
        endforeach()
    else()
        target_link_directories(jpdfium PRIVATE ${QPDF_LIBRARY_DIRS})
        target_link_libraries(jpdfium PRIVATE ${QPDF_LIBRARIES})
    endif()
    target_compile_options(jpdfium PRIVATE ${QPDF_CFLAGS_OTHER})
    target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_QPDF)

    # Optional libdeflate: static archive only, so the bridge keeps zero new
    # runtime dylib dependencies. Probe header + archive; skip cleanly when
    # either is absent (macOS/Linux ship libz via qpdf anyway).
    pkg_check_modules(LIBDEFLATE QUIET libdeflate)
    find_path(JPDFIUM_LIBDEFLATE_INCLUDE_DIR
        NAMES libdeflate.h
        HINTS ${LIBDEFLATE_INCLUDE_DIRS} ${LIBDEFLATE_INCLUDEDIR}
              /opt/homebrew/opt/libdeflate/include /opt/homebrew/include
              /usr/local/include)
    set(_jpdfium_saved_find_library_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
    if(WIN32)
        set(CMAKE_FIND_LIBRARY_SUFFIXES .lib)
        set(_jpdfium_libdeflate_static_names deflate_static libdeflate_static)
    else()
        set(CMAKE_FIND_LIBRARY_SUFFIXES .a)
        set(_jpdfium_libdeflate_static_names
            libdeflate.a libdeflate_static.a deflate_static libdeflate_static
            libdeflate deflate)
    endif()
    find_library(JPDFIUM_LIBDEFLATE_STATIC
        NAMES ${_jpdfium_libdeflate_static_names}
        HINTS ${LIBDEFLATE_LIBRARY_DIRS} ${LIBDEFLATE_LIBDIR}
              /opt/homebrew/opt/libdeflate/lib /opt/homebrew/lib /usr/local/lib)
    set(CMAKE_FIND_LIBRARY_SUFFIXES ${_jpdfium_saved_find_library_suffixes})
    unset(_jpdfium_saved_find_library_suffixes)
    unset(_jpdfium_libdeflate_static_names)
    # On Apple platforms a Homebrew archive may be built only for the host
    # architecture (e.g. arm64) while the target requests x86_64. Inspect the
    # archive and fall back to zlib instead of failing at link time.
    set(_jpdfium_libdeflate_arch_ok TRUE)
    if(APPLE AND EXISTS "${JPDFIUM_LIBDEFLATE_STATIC}")
        set(_jpdfium_libdeflate_required_arches "")
        if(CMAKE_OSX_ARCHITECTURES)
            set(_jpdfium_libdeflate_required_arches ${CMAKE_OSX_ARCHITECTURES})
        elseif(CMAKE_SYSTEM_PROCESSOR)
            set(_jpdfium_libdeflate_required_arches "${CMAKE_SYSTEM_PROCESSOR}")
        endif()
        if(_jpdfium_libdeflate_required_arches)
            execute_process(
                COMMAND lipo -archs "${JPDFIUM_LIBDEFLATE_STATIC}"
                OUTPUT_VARIABLE _jpdfium_libdeflate_archive_arches
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
                RESULT_VARIABLE _jpdfium_libdeflate_lipo_result)
            if(NOT _jpdfium_libdeflate_lipo_result EQUAL 0)
                set(_jpdfium_libdeflate_arch_ok FALSE)
                message(STATUS
                    "libdeflate: unable to inspect ${JPDFIUM_LIBDEFLATE_STATIC} architectures; using zlib")
            else()
                set(_jpdfium_libdeflate_archive_arch_list "${_jpdfium_libdeflate_archive_arches}")
                string(REPLACE " " ";" _jpdfium_libdeflate_archive_arch_list
                    "${_jpdfium_libdeflate_archive_arch_list}")
                foreach(_jpdfium_arch IN LISTS _jpdfium_libdeflate_required_arches)
                    list(FIND _jpdfium_libdeflate_archive_arch_list "${_jpdfium_arch}"
                        _jpdfium_libdeflate_arch_index)
                    if(_jpdfium_libdeflate_arch_index EQUAL -1)
                        set(_jpdfium_libdeflate_arch_ok FALSE)
                        message(STATUS
                            "libdeflate: ${JPDFIUM_LIBDEFLATE_STATIC} has architectures "
                            "'${_jpdfium_libdeflate_archive_arches}', missing requested "
                            "'${_jpdfium_arch}'; using zlib")
                        break()
                    endif()
                endforeach()
                unset(_jpdfium_libdeflate_archive_arch_list)
            endif()
            unset(_jpdfium_libdeflate_archive_arches)
            unset(_jpdfium_libdeflate_lipo_result)
        endif()
        unset(_jpdfium_libdeflate_required_arches)
    endif()
    if(JPDFIUM_LIBDEFLATE_INCLUDE_DIR AND JPDFIUM_LIBDEFLATE_STATIC
       AND _jpdfium_libdeflate_arch_ok
       AND EXISTS "${JPDFIUM_LIBDEFLATE_INCLUDE_DIR}/libdeflate.h"
       AND EXISTS "${JPDFIUM_LIBDEFLATE_STATIC}"
       AND JPDFIUM_LIBDEFLATE_STATIC MATCHES "\\.(a|lib)$")
        target_include_directories(jpdfium PRIVATE "${JPDFIUM_LIBDEFLATE_INCLUDE_DIR}")
        target_link_libraries(jpdfium PRIVATE "${JPDFIUM_LIBDEFLATE_STATIC}")
        target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_LIBDEFLATE=1)
        message(STATUS "libdeflate: enabled (static: ${JPDFIUM_LIBDEFLATE_STATIC})")
    elseif(NOT _jpdfium_libdeflate_arch_ok)
        # Architecture mismatch was already reported above; keep zlib.
    else()
        message(STATUS "libdeflate: not found; using zlib")
    endif()
    unset(_jpdfium_libdeflate_arch_ok)

    # Pl_DCT's jpeg_set_quality callback needs libjpeg symbols directly.
    find_package(JPEG REQUIRED)
    if(JPDFIUM_SINGLE_LIBRARY)
        if(TURBOJPEG_INCLUDE AND _jpdfium_turbojpeg_archive)
            set(_jpdfium_jpeg_archive "${_jpdfium_turbojpeg_archive}")
        elseif(CMAKE_BUILD_TYPE MATCHES "Debug" AND JPEG_LIBRARY_DEBUG)
            set(_jpdfium_jpeg_archive "${JPEG_LIBRARY_DEBUG}")
        elseif(JPEG_LIBRARY_RELEASE)
            set(_jpdfium_jpeg_archive "${JPEG_LIBRARY_RELEASE}")
        else()
            list(GET JPEG_LIBRARIES 0 _jpdfium_jpeg_archive)
        endif()
        if(NOT _jpdfium_jpeg_archive OR
           _jpdfium_jpeg_archive STREQUAL "optimized" OR _jpdfium_jpeg_archive STREQUAL "debug")
            message(FATAL_ERROR
                "JPDFIUM_SINGLE_LIBRARY could not determine a static JPEG archive; "
                "JPEG_LIBRARIES=${JPEG_LIBRARIES}")
        endif()
        if(CMAKE_OSX_ARCHITECTURES)
            set(_jpdfium_partial_link_flags "")
            foreach(_jpdfium_arch IN LISTS CMAKE_OSX_ARCHITECTURES)
                list(APPEND _jpdfium_partial_link_flags -arch "${_jpdfium_arch}")
            endforeach()
        elseif(CMAKE_CXX_COMPILER_TARGET)
            set(_jpdfium_partial_link_flags "--target=${CMAKE_CXX_COMPILER_TARGET}")
        else()
            set(_jpdfium_partial_link_flags "")
        endif()
        if(MSVC)
            find_program(JPDFIUM_LLVM_NM NAMES llvm-nm HINTS "$ENV{ProgramFiles}/LLVM/bin" REQUIRED)
            find_program(JPDFIUM_LLVM_OBJCOPY NAMES llvm-objcopy HINTS "$ENV{ProgramFiles}/LLVM/bin" REQUIRED)
            set(_jpdfium_nm "${JPDFIUM_LLVM_NM}")
            set(_jpdfium_objcopy "${JPDFIUM_LLVM_OBJCOPY}")
            set(_jpdfium_jpeg_object "${CMAKE_CURRENT_BINARY_DIR}/jpdfium_jpeg.lib")
        else()
            set(_jpdfium_nm "${CMAKE_NM}")
            set(_jpdfium_objcopy "${CMAKE_OBJCOPY}")
            set(_jpdfium_jpeg_object "${CMAKE_CURRENT_BINARY_DIR}/jpdfium_jpeg${CMAKE_CXX_OUTPUT_EXTENSION}")
        endif()
        add_custom_command(
            OUTPUT "${_jpdfium_jpeg_object}"
            COMMAND ${CMAKE_COMMAND}
                -DARCHIVE=${_jpdfium_jpeg_archive}
                -DOUTPUT=${_jpdfium_jpeg_object}
                -DCXX=${CMAKE_CXX_COMPILER}
                "-DFLAGS=${_jpdfium_partial_link_flags}"
                -DNM=${_jpdfium_nm}
                -DOBJCOPY=${_jpdfium_objcopy}
                -DAPPLE=${APPLE}
                -DMSVC=${MSVC}
                "-DKEEP_REGEX=^_?(jpeg_|tj)"
                "-DDROP_REGEX=^_?jpeg_(simd_|idct_|fdct_)"
                -P ${CMAKE_SOURCE_DIR}/cmake/localize-static-archive.cmake
            DEPENDS "${_jpdfium_jpeg_archive}" "${CMAKE_SOURCE_DIR}/cmake/localize-static-archive.cmake"
            COMMENT "Localizing libjpeg internals from ${_jpdfium_jpeg_archive}"
            VERBATIM)
        if(MSVC)
            add_custom_target(jpdfium_jpeg DEPENDS "${_jpdfium_jpeg_object}")
            add_dependencies(jpdfium jpdfium_jpeg)
            target_link_libraries(jpdfium PRIVATE "${_jpdfium_jpeg_object}")
        else()
            set_source_files_properties("${_jpdfium_jpeg_object}" PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
            target_sources(jpdfium PRIVATE "${_jpdfium_jpeg_object}")
        endif()
        target_include_directories(jpdfium PRIVATE ${JPEG_INCLUDE_DIRS})
    else()
        target_link_libraries(jpdfium PRIVATE JPEG::JPEG)
    endif()
    # Silence qpdf's PointerHolder transition #warning (treated as error by
    # CMAKE_COMPILE_WARNING_AS_ERROR). The bridge uses the modern
    # std::shared_ptr qpdf API (e.g. QPDFWriter::getBufferSharedPointer) and
    # never references PointerHolder directly.
    target_compile_definitions(jpdfium PRIVATE POINTERHOLDER_TRANSITION)

    # pugixml - XMP metadata XML parsing
    pkg_check_modules(PUGIXML REQUIRED IMPORTED_TARGET pugixml)
    target_link_libraries(jpdfium PRIVATE PkgConfig::PUGIXML)
    target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_PUGIXML)

    # libunibreak - grapheme cluster boundaries. vcpkg's port ships a CMake
    # config but not a .pc file, so on Windows the pkg_check_modules lookup
    # fails. Fall back to find_library / find_path when pkg-config can't
    # locate it.
    pkg_check_modules(UNIBREAK IMPORTED_TARGET libunibreak)
    if(UNIBREAK_FOUND)
        target_link_libraries(jpdfium PRIVATE PkgConfig::UNIBREAK)
    else()
        find_library(UNIBREAK_LIB NAMES unibreak libunibreak REQUIRED)
        find_path(UNIBREAK_INCLUDE_DIR NAMES unibreakdef.h linebreak.h REQUIRED)
        target_link_libraries(jpdfium PRIVATE "${UNIBREAK_LIB}")
        target_include_directories(jpdfium PRIVATE "${UNIBREAK_INCLUDE_DIR}")
        message(STATUS "  libunibreak (find_library fallback): ${UNIBREAK_LIB}")
    endif()
    target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_UNIBREAK)

    message(STATUS "JPDFium native libraries: PCRE2, FreeType, HarfBuzz, ICU4C, qpdf, pugixml, libunibreak")

    if(WIN32)
        # windows.h defines min and max as macros, which clobber std::min /
        # std::max in jpdfium_redact.cpp (overlapRatio) and probably other
        # call sites. NOMINMAX suppresses those macros so the std:: versions
        # work as expected. WIN32_LEAN_AND_MEAN also trims unneeded headers.
        target_compile_definitions(jpdfium PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        # The bridge uses POSIX helpers (strdup, fopen, etc.) directly. On MSVC
        # these trigger C4996 deprecation warnings which are promoted to
        # errors by CMAKE_COMPILE_WARNING_AS_ERROR. _CRT_SECURE_NO_WARNINGS
        # silences deprecation for the secure-CRT transition, and
        # _CRT_NONSTDC_NO_WARNINGS silences deprecation for POSIX names.
        target_compile_definitions(jpdfium PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
    endif()

    # Hermetic natives jar: the publish workflows bundle each third-party
    # dynamic dependency (pcre2, freetype, icu, qpdf, pugixml,
    # libunibreak - and their transitive deps) next to libjpdfium.* in the
    # platform's natives jar so downstream users don't need apt/brew installs.
    # The bridge needs to look in its own directory FIRST for those deps:
    if(APPLE)
        # macOS dyld: @loader_path resolves to the dir of the loading binary.
        set_target_properties(jpdfium PROPERTIES
            INSTALL_RPATH "@loader_path"
            BUILD_RPATH "@loader_path")
    elseif(UNIX)
        # Linux ld.so: $ORIGIN is the dir of the loading binary. -z origin
        # enables it; the literal $ORIGIN must reach the linker unexpanded.
        set_target_properties(jpdfium PROPERTIES
            INSTALL_RPATH "\$ORIGIN"
            BUILD_RPATH "\$ORIGIN")
        target_link_options(jpdfium PRIVATE "-Wl,-rpath,\$ORIGIN" "-Wl,-z,origin")
    endif()
    # Windows has no RUNPATH equivalent - the NativeLoader pre-loads each
    # dep by absolute path on Windows specifically (see Java side).

    set_target_properties(jpdfium PROPERTIES
        OUTPUT_NAME "jpdfium"
        POSITION_INDEPENDENT_CODE ON)
    if(DEFINED _jpdfium_shared_san_flag)
      target_link_options(jpdfium PRIVATE ${_jpdfium_shared_san_flag})
    endif()

    # Platform-specific linker flags
    # Under a sanitizer build the bridge references __asan_*/__ubsan_* runtime
    # symbols that are only resolved at the final EXECUTABLE, so the shared lib
    # must not demand them at its own link time (--no-undefined / -undefined,error
    # would fail). The sanitizer build is a test/fuzz configuration only; the
    # strict checks stay on for normal release builds.
    if(JPDFIUM_OS STREQUAL "linux" OR JPDFIUM_OS STREQUAL "freebsd" OR JPDFIUM_OS STREQUAL "openbsd")
        if(NOT JPDFIUM_SANITIZE)
            target_link_options(jpdfium PRIVATE -Wl,--no-undefined)
        endif()
    elseif(JPDFIUM_OS STREQUAL "darwin")
        if(NOT JPDFIUM_SANITIZE)
            target_link_options(jpdfium PRIVATE -Wl,-undefined,error)
        endif()
    endif()

    add_custom_command(TARGET jpdfium POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${NATIVES_RESOURCES}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:jpdfium> ${NATIVES_RESOURCES}/$<TARGET_FILE_NAME:jpdfium>
        COMMENT "Copied lib${JPDFIUM_LIB_NAME}${JPDFIUM_LIB_EXTENSION} → jpdfium-natives-${JPDFIUM_PLATFORM} resources")

    # Also copy libpdfium shared lib(s) if they exist (needed at runtime).
    # With EmbedPDF component build, there may be multiple .so files.
    file(GLOB PDFIUM_SHARED_LIBS "${PDFIUM_LIB_DIR}/lib*${CMAKE_SHARED_LIBRARY_SUFFIX}")
    if(PDFIUM_SHARED_LIBS)
        add_custom_command(TARGET jpdfium POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy ${PDFIUM_SHARED_LIBS} ${NATIVES_RESOURCES}/
            COMMENT "Copied libpdfium → natives resources")
    endif()

    # Generate native-libs.txt manifest for Java NativeLoader
    add_custom_command(TARGET jpdfium POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            -DNATIVES_DIR=${NATIVES_RESOURCES}
            -DLIB_SUFFIX=${CMAKE_SHARED_LIBRARY_SUFFIX}
            -P ${CMAKE_SOURCE_DIR}/cmake/generate-native-libs-txt.cmake
        COMMENT "Generated native-libs.txt")

else()
    # Stub target is the default "jpdfium" for Java tests
    add_library(jpdfium ALIAS jpdfium_stub)

    add_custom_command(TARGET jpdfium_stub POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${NATIVES_RESOURCES}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:jpdfium_stub> ${NATIVES_RESOURCES}/${JPDFIUM_LIB_NAME}${JPDFIUM_LIB_EXTENSION}
        COMMENT "Copied stub ${JPDFIUM_LIB_NAME}${JPDFIUM_LIB_EXTENSION} → jpdfium-natives-${JPDFIUM_PLATFORM} resources")

    add_custom_command(TARGET jpdfium_stub POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            -DNATIVES_DIR=${NATIVES_RESOURCES}
            -DLIB_SUFFIX=${JPDFIUM_LIB_EXTENSION}
            -P ${CMAKE_SOURCE_DIR}/cmake/generate-native-libs-txt.cmake
        COMMENT "Generated native-libs.txt for stub")

    # The loader fails closed when the manifest is absent, so the stub has to
    # ship the same integrity manifest the real natives bundle does.
    add_custom_command(TARGET jpdfium_stub POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            -DNATIVES_DIR=${NATIVES_RESOURCES}
            -DLIB_SUFFIX=${JPDFIUM_LIB_EXTENSION}
            -P ${CMAKE_SOURCE_DIR}/cmake/generate-native-libs-sha256.cmake
        COMMENT "Generated native-libs.sha256 for stub")

    # Also stage into native/dist/<platform>, which is where the Gradle natives
    # conventions read from. processResources lists the staged dir first with
    # DuplicatesStrategy.EXCLUDE, so an empty staged manifest would otherwise
    # shadow the generated one above and the loader would refuse to start.
    add_custom_command(TARGET jpdfium_stub POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            ${CMAKE_SOURCE_DIR}/dist/${JPDFIUM_PLATFORM}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:jpdfium_stub>
            ${CMAKE_SOURCE_DIR}/dist/${JPDFIUM_PLATFORM}/${JPDFIUM_LIB_NAME}${JPDFIUM_LIB_EXTENSION}
        COMMAND ${CMAKE_COMMAND}
            -DNATIVES_DIR=${CMAKE_SOURCE_DIR}/dist/${JPDFIUM_PLATFORM}
            -DLIB_SUFFIX=${JPDFIUM_LIB_EXTENSION}
            -P ${CMAKE_SOURCE_DIR}/cmake/generate-native-libs-txt.cmake
        COMMAND ${CMAKE_COMMAND}
            -DNATIVES_DIR=${CMAKE_SOURCE_DIR}/dist/${JPDFIUM_PLATFORM}
            -DLIB_SUFFIX=${JPDFIUM_LIB_EXTENSION}
            -P ${CMAKE_SOURCE_DIR}/cmake/generate-native-libs-sha256.cmake
        COMMENT "Staged stub ${JPDFIUM_PLATFORM} into native/dist for Gradle")
endif()

if(JPDFIUM_USE_PDFIUM)
    include(CheckSymbolExists)
    set(CMAKE_REQUIRED_INCLUDES "${PDFIUM_INCLUDE_DIR}")
    # A Skia prebuild drops lib/pdfium-use-skia next to the library. The
    # header's FPDF_RenderPageSkia declaration is guarded by PDF_USE_SKIA,
    # which only the PDFium build itself defines, so a header probe cannot
    # detect a Skia build from the outside; keep it as a fallback for
    # consumers that define PDF_USE_SKIA themselves.
    if(EXISTS "${PDFIUM_LIB_DIR}/pdfium-use-skia")
        set(JPDFIUM_HAS_SKIA TRUE)
    else()
        check_symbol_exists(FPDF_RenderPageSkia "fpdfview.h" JPDFIUM_HAS_SKIA)
    endif()
    if(NOT JPDFIUM_HAS_SKIA)
        message(STATUS "Skia check: FPDF_RenderPageSkia not found (using standard AGG renderer backend)")
    else()
        message(STATUS "Skia check: FPDF_RenderPageSkia found, Skia backend confirmed")
        # The bridge sources gate Skia paths on #ifdef JPDFIUM_HAS_SKIA.
        target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAS_SKIA=1)
    endif()

    # DeviceCMYK support is probed from the PDFium header, not with
    # check_symbol_exists: that macro links a test executable, and the PDFium
    # library is not linked at configure time. The prebuilt tarball ships the
    # header and the library together, so a declaration in fpdf_edit.h means
    # the symbol is available. jpdfium_color.cpp gates those paths on the
    # definitions below and reports the outcome through
    # jpdfium_color_capabilities().
    set(JPDFIUM_FPDF_EDIT_HEADER "${PDFIUM_INCLUDE_DIR}/fpdf_edit.h")
    set(JPDFIUM_EPDF_EDIT_HEADER "${PDFIUM_INCLUDE_DIR}/epdf_edit.h")
    if(EXISTS "${JPDFIUM_FPDF_EDIT_HEADER}")
        file(READ "${JPDFIUM_FPDF_EDIT_HEADER}" JPDFIUM_EDIT_CONTENT)
        # EmbedPDF keeps its additions in epdf_edit.h on newer revisions and
        # folds them into fpdf_edit.h in older/prebuilt headers. Read both.
        if(EXISTS "${JPDFIUM_EPDF_EDIT_HEADER}")
            file(READ "${JPDFIUM_EPDF_EDIT_HEADER}" JPDFIUM_EPDF_CONTENT)
            string(APPEND JPDFIUM_EDIT_CONTENT "\n${JPDFIUM_EPDF_CONTENT}")
            unset(JPDFIUM_EPDF_CONTENT)
        endif()

        # The CMYK setters alone are not enough: without the colour-space probe
        # the converter cannot tell DeviceCMYK from ICC/spot/pattern colours,
        # and without FPDFFormObj_MarkDirty edits inside form XObjects are
        # silently discarded by FPDFPage_GenerateContent().
        foreach(cmyk_symbol
                FPDFPageObj_SetFillColorCMYK
                FPDFPageObj_GetFillColorCMYK
                FPDFPageObj_SetStrokeColorCMYK
                FPDFPageObj_GetStrokeColorCMYK
                FPDFPageObj_GetFillColorSpace
                FPDFPageObj_GetStrokeColorSpace
                FPDFFormObj_MarkDirty
                FPDFFormObj_GetObjectNumber
                FPDFImageObj_HasTransparency
                FPDFPageObj_GetFillColorComponents
                FPDFPageObj_GetStrokeColorComponents
                FPDFPageObj_GetFillColorIccProfile
                FPDFPageObj_GetStrokeColorIccProfile)
            string(FIND "${JPDFIUM_EDIT_CONTENT}" "${cmyk_symbol}" JPDFIUM_CMYK_VECTOR_POS)
            if(JPDFIUM_CMYK_VECTOR_POS LESS 0)
                set(JPDFIUM_CMYK_VECTOR_MISSING "${JPDFIUM_CMYK_VECTOR_MISSING} ${cmyk_symbol}")
            endif()
        endforeach()

        if(NOT JPDFIUM_CMYK_VECTOR_MISSING)
            message(STATUS "CMYK check: page-object accessors, colour-space probe and form dirty marker found (vector CMYK enabled)")
            target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAVE_CMYK_API=1)
        else()
            message(STATUS "CMYK check: missing${JPDFIUM_CMYK_VECTOR_MISSING} (vector CMYK unavailable)")
        endif()
        unset(JPDFIUM_CMYK_VECTOR_MISSING)
        unset(JPDFIUM_CMYK_VECTOR_POS)

        # EPDFImageObj_SetJpeg (EmbedPDF fork extension) embeds a raw JPEG
        # buffer as a page-object image; it is the only public route to a
        # 4-component DeviceCMYK image XObject.
        string(FIND "${JPDFIUM_EDIT_CONTENT}" "EPDFImageObj_SetJpeg" JPDFIUM_CMYK_IMAGE_POS)
        if(JPDFIUM_CMYK_IMAGE_POS GREATER -1)
            message(STATUS "CMYK check: EPDFImageObj_SetJpeg found (CMYK image conversion enabled)")
            target_compile_definitions(jpdfium PRIVATE JPDFIUM_HAVE_EPDF_JPEG=1)
        else()
            message(STATUS "CMYK check: EPDFImageObj_SetJpeg not found (CMYK image conversion unavailable)")
        endif()

        unset(JPDFIUM_EDIT_CONTENT)
    endif()
    unset(JPDFIUM_FPDF_EDIT_HEADER)
    unset(JPDFIUM_EPDF_EDIT_HEADER)
endif()

if(JPDFIUM_BUILD_TESTS)
    enable_testing()
    add_executable(native_smoke bridge/tests/smoke.cpp)
    target_include_directories(native_smoke PRIVATE bridge/include)
    if(MSVC)
        target_compile_options(native_smoke PRIVATE /W4 /WX)
    else()
        target_compile_options(native_smoke PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    if(JPDFIUM_USE_PDFIUM)
        target_link_libraries(native_smoke PRIVATE jpdfium)
    else()
        target_link_libraries(native_smoke PRIVATE jpdfium_stub)
    endif()
    add_test(NAME native_smoke COMMAND native_smoke)

    # Handle-safety and writer harness: regressions for the execution-domain
    # migration's native changes (handle validation, writer finalization).
    # Runs inside the bridge with no JVM, so ASan/UBSan does not have to
    # coexist with HotSpot's SIGSEGV handling.
    add_executable(handle_safety bridge/tests/handle_safety.cpp)
    target_include_directories(handle_safety PRIVATE bridge/include)
    if(MSVC)
        target_compile_options(handle_safety PRIVATE /W4 /WX)
    else()
        target_compile_options(handle_safety PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    if(JPDFIUM_USE_PDFIUM)
        target_link_libraries(handle_safety PRIVATE jpdfium)
    else()
        # The stub has no handle registries and answers with canned success
        # values, so the harness skips its rejection assertions in this mode.
        target_link_libraries(handle_safety PRIVATE jpdfium_stub)
        target_compile_definitions(handle_safety PRIVATE JPDFIUM_STUB_BUILD=1)
    endif()
    if(MSVC)
        # The harness writes scratch PDFs with fopen like the bridge itself
        # does, so it needs the same CRT deprecation opt-out the library gets.
        # /WX turns the otherwise-fatal C4996 into a build break on Windows.
        target_compile_definitions(handle_safety PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
    endif()
    add_test(NAME handle_safety COMMAND handle_safety)

    # Prices the validation the registries add to every handle decode, so the
    # correctness cost is a measured number rather than an assumption.
    # Self-contained (local table + stdlib only): no bridge link needed, and
    # it must run via CTest like handle_safety does.
    add_executable(registry_cost bridge/tests/registry_cost.cpp)
    target_include_directories(registry_cost PRIVATE bridge/include)
    if(NOT MSVC)
        target_compile_options(registry_cost PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    add_test(NAME registry_cost COMMAND registry_cost)
    add_executable(staging_publish bridge/tests/staging_publish.cpp)
    target_include_directories(staging_publish PRIVATE bridge/include bridge/src)
    if(NOT MSVC)
        target_compile_options(staging_publish PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    add_test(NAME staging_publish COMMAND staging_publish)
    # Test environment. ENVIRONMENT is a whole-property value, so every
    # contributor has to append here: setting it twice silently drops the first
    # assignment, which previously cost the component-build library path as soon
    # as the UBSan options were added.
    set(_jpdfium_test_env "")
    # Component PDFium builds: the sibling libpdfium.* lives in PDFIUM_LIB_DIR
    # and is only resolvable at test time via the library search path.
    if(JPDFIUM_USE_PDFIUM AND PDFIUM_LINK_MODE STREQUAL "component")
        if(JPDFIUM_OS STREQUAL "darwin")
            set(_jpdfium_test_env
                "DYLD_LIBRARY_PATH=${PDFIUM_LIB_DIR}:$ENV{DYLD_LIBRARY_PATH}")
        elseif(JPDFIUM_OS STREQUAL "linux" OR JPDFIUM_OS STREQUAL "freebsd" OR JPDFIUM_OS STREQUAL "openbsd")
            set(_jpdfium_test_env
                "LD_LIBRARY_PATH=${PDFIUM_LIB_DIR}:$ENV{LD_LIBRARY_PATH}")
        endif()
    endif()
    # UBSan findings must fail the run rather than merely print, so a latent
    # overflow in the writer's budget arithmetic cannot pass silently.
    if(JPDFIUM_SANITIZE AND NOT MSVC)
        string(FIND "${JPDFIUM_SANITIZE}" "undefined" _has_ubsan)
        if(NOT _has_ubsan EQUAL -1)
            set(_ubsan_env "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")
            if(_jpdfium_test_env STREQUAL "")
                set(_jpdfium_test_env "${_ubsan_env}")
            else()
                set(_jpdfium_test_env "${_jpdfium_test_env};${_ubsan_env}")
            endif()
        endif()
    endif()
    if(NOT _jpdfium_test_env STREQUAL "")
        set_tests_properties(native_smoke handle_safety PROPERTIES
            ENVIRONMENT "${_jpdfium_test_env}")
    endif()
    # handle_safety reads a real PDF fixture by relative path, and CTest runs
    # from the build directory, so the path must be anchored at the repo root.
    set_tests_properties(handle_safety PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
endif()

if(JPDFIUM_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "JPDFIUM_BUILD_FUZZERS requires Clang (-fsanitize=fuzzer)")
    endif()
    # Match the fuzzer sanitizer set to the build's configured sanitizers.
    # ClusterFuzzLite builds ASan only and its bad-build check rejects a binary
    # that also contains UBSan; the GitHub job still requests both.
    set(JPDFIUM_FUZZ_SANITIZE "${JPDFIUM_SANITIZE}")
    if(NOT JPDFIUM_FUZZ_SANITIZE)
        set(JPDFIUM_FUZZ_SANITIZE "address")
    endif()

    # The libFuzzer convention for fuzz-only limits; the bridge uses it to
    # shrink kMaxInMemorySaveBytes under the fuzzer's RSS limit.
    if(JPDFIUM_USE_PDFIUM)
        target_compile_definitions(jpdfium PRIVATE FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
        # Instrument the bridge itself, not only the tiny harness. Without
        # this, libFuzzer sees almost no coverage from the PDF parser and
        # mutation is effectively blind. Do not add fuzzer-no-link when the
        # ordinary native tests are enabled: they link the same objects without
        # the libFuzzer runtime and would fail with unresolved coverage hooks.
        if(NOT JPDFIUM_BUILD_TESTS)
            target_compile_options(jpdfium PRIVATE -fsanitize=fuzzer-no-link
                                   -fno-omit-frame-pointer)
        endif()
    endif()
    add_executable(jpdfium_fuzz bridge/fuzz/jpdfium_fuzz.cpp)
    target_include_directories(jpdfium_fuzz PRIVATE bridge/include)
    target_compile_options(jpdfium_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE}
                           -fno-omit-frame-pointer -g)
    target_link_options(jpdfium_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE})
    if(JPDFIUM_USE_PDFIUM)
        target_link_libraries(jpdfium_fuzz PRIVATE jpdfium)
        if(PDFIUM_LINK_MODE STREQUAL "component")
            target_link_options(jpdfium_fuzz PRIVATE "-Wl,-rpath,${PDFIUM_LIB_DIR}")
        endif()
    else()
        target_link_libraries(jpdfium_fuzz PRIVATE jpdfium_stub)
    endif()

    add_executable(jpdfium_lifecycle_fuzz bridge/fuzz/jpdfium_lifecycle_fuzz.cpp)
    target_include_directories(jpdfium_lifecycle_fuzz PRIVATE bridge/include)
    target_compile_options(jpdfium_lifecycle_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE}
                           -fno-omit-frame-pointer -g)
    target_link_options(jpdfium_lifecycle_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE})
    if(JPDFIUM_USE_PDFIUM)
        target_link_libraries(jpdfium_lifecycle_fuzz PRIVATE jpdfium)
        if(PDFIUM_LINK_MODE STREQUAL "component")
            target_link_options(jpdfium_lifecycle_fuzz PRIVATE "-Wl,-rpath,${PDFIUM_LIB_DIR}")
        endif()
    else()
        target_link_libraries(jpdfium_lifecycle_fuzz PRIVATE jpdfium_stub)
    endif()

    add_executable(jpdfium_codec_fuzz bridge/fuzz/jpdfium_codec_fuzz.cpp)
    target_include_directories(jpdfium_codec_fuzz PRIVATE bridge/include)
    target_compile_options(jpdfium_codec_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE}
                           -fno-omit-frame-pointer -g)
    target_link_options(jpdfium_codec_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE})
    if(JPDFIUM_USE_PDFIUM)
        target_link_libraries(jpdfium_codec_fuzz PRIVATE jpdfium)
        if(PDFIUM_LINK_MODE STREQUAL "component")
            target_link_options(jpdfium_codec_fuzz PRIVATE "-Wl,-rpath,${PDFIUM_LIB_DIR}")
        endif()
    else()
        target_link_libraries(jpdfium_codec_fuzz PRIVATE jpdfium_stub)
    endif()

    add_executable(jpdfium_font_fuzz bridge/fuzz/jpdfium_font_fuzz.cpp)
    target_include_directories(jpdfium_font_fuzz PRIVATE bridge/include)
    target_compile_options(jpdfium_font_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE}
                           -fno-omit-frame-pointer -g)
    target_link_options(jpdfium_font_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE})
    if(JPDFIUM_USE_PDFIUM)
        target_link_libraries(jpdfium_font_fuzz PRIVATE jpdfium)
        if(PDFIUM_LINK_MODE STREQUAL "component")
            target_link_options(jpdfium_font_fuzz PRIVATE "-Wl,-rpath,${PDFIUM_LIB_DIR}")
        endif()
    else()
        target_link_libraries(jpdfium_font_fuzz PRIVATE jpdfium_stub)
    endif()

    add_executable(jpdfium_stream_fuzz bridge/fuzz/jpdfium_stream_fuzz.cpp)
    target_include_directories(jpdfium_stream_fuzz PRIVATE bridge/include)
    target_compile_options(jpdfium_stream_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE}
                           -fno-omit-frame-pointer -g)
    target_link_options(jpdfium_stream_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE})
    if(JPDFIUM_USE_PDFIUM)
        target_link_libraries(jpdfium_stream_fuzz PRIVATE jpdfium)
        if(PDFIUM_LINK_MODE STREQUAL "component")
            target_link_options(jpdfium_stream_fuzz PRIVATE "-Wl,-rpath,${PDFIUM_LIB_DIR}")
        endif()
    else()
        target_link_libraries(jpdfium_stream_fuzz PRIVATE jpdfium_stub)
    endif()

    add_executable(jpdfium_filter_fuzz bridge/fuzz/jpdfium_filter_fuzz.cpp)
    target_include_directories(jpdfium_filter_fuzz PRIVATE bridge/include)
    target_compile_options(jpdfium_filter_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE}
                           -fno-omit-frame-pointer -g)
    target_link_options(jpdfium_filter_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE})
    if(JPDFIUM_USE_PDFIUM)
        target_link_libraries(jpdfium_filter_fuzz PRIVATE jpdfium)
        if(PDFIUM_LINK_MODE STREQUAL "component")
            target_link_options(jpdfium_filter_fuzz PRIVATE "-Wl,-rpath,${PDFIUM_LIB_DIR}")
        endif()
    else()
        target_link_libraries(jpdfium_filter_fuzz PRIVATE jpdfium_stub)
    endif()

    # Fast parse-only target. jpdfium_fuzz spends its budget on repair,
    # zopfli and redact and runs at about 1-3 exec/s.
    add_executable(jpdfium_parse_fuzz bridge/fuzz/jpdfium_parse_fuzz.cpp)
    target_include_directories(jpdfium_parse_fuzz PRIVATE bridge/include)
    target_compile_options(jpdfium_parse_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE}
                           -fno-omit-frame-pointer -g)
    target_link_options(jpdfium_parse_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE})
    if(JPDFIUM_USE_PDFIUM)
        target_link_libraries(jpdfium_parse_fuzz PRIVATE jpdfium)
        if(PDFIUM_LINK_MODE STREQUAL "component")
            target_link_options(jpdfium_parse_fuzz PRIVATE "-Wl,-rpath,${PDFIUM_LIB_DIR}")
        endif()
    else()
        target_link_libraries(jpdfium_parse_fuzz PRIVATE jpdfium_stub)
    endif()

    # Feature-level targets keep document mutation and redaction paths out of
    # the parser target: split/merge/crop/sanitize and redaction/metadata each
    # get a dedicated corpus and crash artifact.
    foreach(feature_target IN ITEMS jpdfium_document_ops_fuzz jpdfium_redact_fuzz)
        add_executable(${feature_target} bridge/fuzz/${feature_target}.cpp)
        target_include_directories(${feature_target} PRIVATE bridge/include)
        target_compile_options(${feature_target} PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE}
                               -fno-omit-frame-pointer -g)
        target_link_options(${feature_target} PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE})
        if(JPDFIUM_USE_PDFIUM)
            target_link_libraries(${feature_target} PRIVATE jpdfium)
            if(PDFIUM_LINK_MODE STREQUAL "component")
                target_link_options(${feature_target} PRIVATE "-Wl,-rpath,${PDFIUM_LIB_DIR}")
            endif()
        else()
            target_link_libraries(${feature_target} PRIVATE jpdfium_stub)
        endif()
    endforeach()

    # Standalone differential fuzzer for PreadBlockCache, BufferedFdWriter, and
    # WriteAndPublishFd (header-only, zero PDFium startup overhead).
    add_executable(jpdfium_io_cache_fuzz bridge/fuzz/jpdfium_io_cache_fuzz.cpp)
    target_include_directories(jpdfium_io_cache_fuzz PRIVATE bridge/include bridge/src)
    target_compile_options(jpdfium_io_cache_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE}
                           -fno-omit-frame-pointer -g)
    target_link_options(jpdfium_io_cache_fuzz PRIVATE -fsanitize=fuzzer,${JPDFIUM_FUZZ_SANITIZE})
endif()

# Install target
if(JPDFIUM_USE_PDFIUM)
    install(TARGETS jpdfium
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin)
endif()
install(DIRECTORY bridge/include/ DESTINATION include)
