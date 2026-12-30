cmake_minimum_required(VERSION 3.16)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ========================================
# AUTO-DETECT AND CONFIGURE VCPKG
# ========================================
# Check for VCPKG_ROOT environment variable first
if(NOT CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
    message(STATUS "Using vcpkg toolchain from VCPKG_ROOT: ${CMAKE_TOOLCHAIN_FILE}")
endif()

# Fallback: Check common vcpkg installation locations
if(NOT CMAKE_TOOLCHAIN_FILE)
    set(VCPKG_PATHS 
        "$ENV{HOME}/vcpkg"
        "/usr/local/vcpkg"
        "/opt/vcpkg"
        "${CMAKE_SOURCE_DIR}/../vcpkg"
        "${CMAKE_SOURCE_DIR}/vcpkg"
    )
    
    foreach(VCPKG_PATH ${VCPKG_PATHS})
        if(EXISTS "${VCPKG_PATH}/scripts/buildsystems/vcpkg.cmake")
            set(CMAKE_TOOLCHAIN_FILE "${VCPKG_PATH}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
            message(STATUS "Auto-detected vcpkg toolchain at: ${CMAKE_TOOLCHAIN_FILE}")
            break()
        endif()
    endforeach()
endif()

# If vcpkg is found, set it up
if(CMAKE_TOOLCHAIN_FILE AND EXISTS "${CMAKE_TOOLCHAIN_FILE}")
    message(STATUS "vcpkg toolchain configured: ${CMAKE_TOOLCHAIN_FILE}")
else()
    message(STATUS "vcpkg not found; using system/Homebrew packages (vcpkg is only needed for e.g. a VAAPI FFmpeg on Linux).")
endif()
# One macOS SDK for compiler, linker and find modules; follows xcode-select /
# DEVELOPER_DIR and re-configures when the SDK changes. Must precede project().
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/AppleSdk.cmake)
project(zm-next-core VERSION 0.2.0 LANGUAGES CXX)

# vcpkg copies a target's DLLs next to it inside the link step. Targets share
# output folders (core\ holds several test exes; a plugin folder holds its
# bench tool), so parallel links copy the same DLL at once and fail with "file
# in use". Run links one at a time; compiles stay parallel.
if(WIN32 AND CMAKE_GENERATOR MATCHES "Ninja")
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS zm_link_pool=1)
    set(CMAKE_JOB_POOL_LINK zm_link_pool)
endif()

# ========================================
# SIMD CONFIGURATION
# ========================================
# Option to always enable SIMD
option(ZMP_USE_SIMD "Enable SIMD optimizations (xsimd)" ON)
option(ZM_PORTABLE "Release build without -march=native, for packages (packaging/linux)" OFF)
if(ZMP_USE_SIMD)
  add_definitions(-DZMP_USE_SIMD)
  # Find xsimd headers (Homebrew default and fallback)
  find_path(XSIMD_INCLUDE_DIR xsimd/xsimd.hpp
    PATHS /opt/homebrew/include /usr/local/include
  )
  if(NOT XSIMD_INCLUDE_DIR)
    message(FATAL_ERROR "xsimd/xsimd.hpp not found. Please install xsimd (e.g., brew install xsimd).")
  endif()
  set(ZM_XSIMD_INCLUDES ${XSIMD_INCLUDE_DIR} CACHE INTERNAL "")
endif()

# ========================================
# FFMPEG CONFIGURATION
# ========================================
# ---------- Require FFmpeg ≥ 6.1 ------------------------------------
# 6.1 is what Ubuntu 24.04 ships and the oldest release the tests run against
# (CI job "FFmpeg"). These are its library versions.
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED
    libavformat>=60.16
    libavcodec>=60.31
    libavutil>=58.29
)

# Export for sub-directories
set(ZM_FFMPEG_INCLUDES ${FFMPEG_INCLUDE_DIRS}  CACHE INTERNAL "")
set(ZM_FFMPEG_LIBDIRS  ${FFMPEG_LIBRARY_DIRS}  CACHE INTERNAL "")
set(ZM_FFMPEG_LIBS     ${FFMPEG_LIBRARIES}     CACHE INTERNAL "")

# ========================================
# OPTIONAL CUDA / NVDEC ZERO-COPY GPU PATH (Linux/NVIDIA)
# ========================================
# OFF by default so macOS / CPU builds are unaffected. Enable on a GPU box with
# -DZM_WITH_CUDA=ON (requires CUDA toolkit incl. NPP, FFmpeg built with --enable-
# cuda/--enable-nvdec, and an onnxruntime built with the CUDA execution provider).
option(ZM_WITH_CUDA "Build NVDEC hw-decode + ONNX Runtime CUDA zero-copy detect path" OFF)
if(ZM_WITH_CUDA)
    enable_language(CUDA)
    find_package(CUDAToolkit REQUIRED)
    add_compile_definitions(ZMP_WITH_CUDA)
    message(STATUS "ZM_WITH_CUDA=ON: building NVDEC + ORT CUDA zero-copy GPU path")
else()
    message(STATUS "ZM_WITH_CUDA=OFF: CPU/software decode + detect (default)")
endif()

# GTest from vcpkg. Resolved at the top level so the imported GTest::gtest_main
# target is visible in every add_subdirectory below (core/, plugins/, bench/).
if(WIN32)
    find_package(GTest CONFIG REQUIRED)
    # Everywhere on Windows: keep <windows.h> from defining min/max macros (they
    # break std::min/std::max) and pulling in winsock 1, and expose M_PI.
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _USE_MATH_DEFINES)
endif()

# Include CTest for add_test / enable_testing support
include(CTest)
enable_testing()

# Each ORT plugin caches find_path/find_library results (ORT_INCLUDE, ORT_LIB,
# DD_ORT_LIB, ...). Re-pointing an existing build at another ONNXRUNTIME_ROOT
# would otherwise keep the old headers and import library while the new DLLs
# get deployed, and the plugin then fails to load (Windows error 182, a missing
# ordinal). Drop any cached ORT path that isn't under the current root.
if(ONNXRUNTIME_ROOT)
    file(TO_CMAKE_PATH "${ONNXRUNTIME_ROOT}" _zm_ort_root)
    get_cmake_property(_zm_cache CACHE_VARIABLES)
    foreach(_v ${_zm_cache})
        if(NOT _v MATCHES "(^|_)ORT_(INCLUDE|LIB)$" OR NOT ${_v})
            continue()
        endif()
        file(TO_CMAKE_PATH "${${_v}}" _zm_path)
        set(_zm_root "${_zm_ort_root}/")
        if(WIN32)   # drive letters and folder names compare case-insensitively
            string(TOLOWER "${_zm_path}" _zm_path)
            string(TOLOWER "${_zm_root}" _zm_root)
        endif()
        string(FIND "${_zm_path}" "${_zm_root}" _at)
        if(NOT _at EQUAL 0)
            message(STATUS "${_v} (${${_v}}) is outside ONNXRUNTIME_ROOT; re-finding it")
            unset(${_v} CACHE)
        endif()
    endforeach()
endif()

# Core library (includes the canonical stream socket protocol + WorkerLink)
add_subdirectory(core)

# Plugins
add_subdirectory(plugins)

# ========================================
# MAIN EXECUTABLE
# ========================================
# Main runner for ZM pipelines
find_package(nlohmann_json REQUIRED)
add_executable(zm-core src/zm-core.cpp)
target_link_libraries(zm-core PRIVATE zmcore nlohmann_json::nlohmann_json)

# Facts the worker hello reports. The commit is taken at configure time, so it
# goes stale until CMake re-runs; hardware backends follow the build options.
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
                OUTPUT_VARIABLE ZM_NEXT_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT ZM_NEXT_COMMIT)
    set(ZM_NEXT_COMMIT "unknown")
endif()
set(ZM_HW_BACKEND_LIST "")
if(ZM_WITH_CUDA)
    list(APPEND ZM_HW_BACKEND_LIST cuda)
endif()
if(APPLE AND ZM_WITH_METAL)
    list(APPEND ZM_HW_BACKEND_LIST metal)
endif()
if(ZM_WITH_VAAPI)
    list(APPEND ZM_HW_BACKEND_LIST vaapi)
endif()
if(ZM_WITH_VULKAN)
    list(APPEND ZM_HW_BACKEND_LIST vulkan)
endif()
if(ZM_WITH_OPENVINO)
    list(APPEND ZM_HW_BACKEND_LIST openvino)
endif()
list(JOIN ZM_HW_BACKEND_LIST "," ZM_HW_BACKENDS)
target_compile_definitions(zm-core PRIVATE
    ZM_NEXT_VERSION="${PROJECT_VERSION}" ZM_NEXT_COMMIT="${ZM_NEXT_COMMIT}" ZM_HW_BACKENDS="${ZM_HW_BACKENDS}")
target_include_directories(zm-core PRIVATE ${Boost_INCLUDE_DIRS})
if(APPLE)
    target_include_directories(zm-core PRIVATE /opt/homebrew/include)
endif()

# ========================================
# TOOLS
# ========================================
# zm-infer: per-GPU shared inference daemon (one CUDA context + ORT session for
# every worker on that GPU). CUDA builds only. See plugins/detect_onnx/infer_remote.hpp.
if(ZM_WITH_CUDA)
    find_path(ZMI_ORT_INCLUDE onnxruntime_cxx_api.h
        PATHS ${ONNXRUNTIME_ROOT}/include/onnxruntime ${ONNXRUNTIME_ROOT}/include REQUIRED)
    find_library(ZMI_ORT_LIB NAMES onnxruntime PATHS ${ONNXRUNTIME_ROOT}/lib REQUIRED)
    add_executable(zm-infer src/zm-infer.cpp
        plugins/detect_onnx/detect_engine.cpp plugins/detect_onnx/detect_cuda.cu)
    target_include_directories(zm-infer PRIVATE plugins/detect_onnx ${ZMI_ORT_INCLUDE})
    target_link_libraries(zm-infer PRIVATE zm_infer_remote zm_detect_model ${ZMI_ORT_LIB} CUDA::cudart)
    target_compile_features(zm-infer PRIVATE cxx_std_17)
    target_compile_definitions(zm-infer PRIVATE ZM_NEXT_VERSION="${PROJECT_VERSION}")
endif()

# zm_infer_probe: drives a running zm-infer the way workers do (register, submit,
# timeouts) and reports answered/dropped and round-trip latency. No CUDA needed.
if(NOT WIN32)
    add_executable(zm_infer_probe tools/zm_infer_probe.cpp)
    target_link_libraries(zm_infer_probe PRIVATE zm_infer_remote)
    target_compile_features(zm_infer_probe PRIVATE cxx_std_17)
endif()

# zm-redact: a copy of a recording with people, faces, plates or vehicles covered.
# zm-api runs it as a job. See docs/Redacted_Export.md. Not built on Windows yet.
if(NOT WIN32)
    pkg_check_modules(SWSCALE REQUIRED libswscale)
    add_executable(zm-redact src/zm-redact.cpp src/redact/recording.cpp)
    target_include_directories(zm-redact PRIVATE src plugins/common plugins/overlay plugins/privacy_mask
                               ${ZM_FFMPEG_INCLUDES} ${Boost_INCLUDE_DIRS})
    target_link_directories(zm-redact PRIVATE ${ZM_FFMPEG_LIBDIRS} ${SWSCALE_LIBRARY_DIRS})
    target_link_libraries(zm-redact PRIVATE zmcore nlohmann_json::nlohmann_json ${ZM_FFMPEG_LIBS} ${SWSCALE_LIBRARIES}
                          ${CMAKE_DL_LIBS})
    target_compile_options(zm-redact PRIVATE -Wall -Werror)
endif()

# What to cover on each frame (plain maths).
add_executable(test_redact_plan src/redact/tests/test_redact_plan.cpp)
target_link_libraries(test_redact_plan PRIVATE GTest::gtest_main)
target_compile_features(test_redact_plan PRIVATE cxx_std_20)
add_test(NAME RedactPlanTest COMMAND $<TARGET_FILE:test_redact_plan>)

# The check of a finished copy, and what a model file says its classes are.
add_executable(test_redact_check src/redact/tests/test_redact_check.cpp)
target_include_directories(test_redact_check PRIVATE plugins/privacy_mask)
target_link_libraries(test_redact_check PRIVATE GTest::gtest_main nlohmann_json::nlohmann_json)
target_compile_features(test_redact_check PRIVATE cxx_std_20)
add_test(NAME RedactCheckTest COMMAND $<TARGET_FILE:test_redact_check>)

# wl_dump: live worker-socket probe — connects as a canonical consumer and prints
# every framed message (Hello / Media / Keyframe / Stats / Event / Bye).
add_executable(wl_dump tools/wl_dump.cpp)
target_link_libraries(wl_dump PRIVATE zm_stream_protocol)
target_compile_features(wl_dump PRIVATE cxx_std_20)
# wl_dump.cpp includes zm/net_compat.hpp (core/include) on all platforms.
target_include_directories(wl_dump PRIVATE core/include)
# ...and uses Winsock2 on Windows (AF_UNIX client socket).
if(WIN32)
    target_link_libraries(wl_dump PRIVATE ws2_32)
endif()

# Integration smoke test: drives the built zm-core + plugins through capture_file
# scenarios (decode/record/socket) and asserts end-to-end behavior. Skips itself
# gracefully if ffmpeg is unavailable. Depends on zm-core + wl_dump + plugins.
# The script is POSIX shell (signals, /tmp sockets), so Windows skips it.
if(NOT WIN32)
    add_test(NAME IntegrationSmoke
             COMMAND bash ${CMAKE_SOURCE_DIR}/tests/integration/integration_smoke.sh ${CMAKE_BINARY_DIR})
    # RUN_SERIAL: the script waits fixed times for each worker to produce output, and
    # failed about one run in five when it shared the CPUs with the other suites.
    set_tests_properties(IntegrationSmoke PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)

    # The plugin catalog on the built binary: bundled and third-party folders,
    # rejected ones, and a pipeline that names a plugin which isn't installed.
    # It copies zm-core into a tree of its own, which on Windows would also need
    # every DLL beside it.
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME CatalogCliTest
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/catalog_cli.py ${CMAKE_BINARY_DIR})
        set_tests_properties(CatalogCliTest PROPERTIES TIMEOUT 120)

        # A redacted copy of a made-up recording, from file to file.
        add_test(NAME RedactExportTest
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/redact_export.py ${CMAKE_BINARY_DIR})
        set_tests_properties(RedactExportTest PROPERTIES TIMEOUT 300)
    endif()
endif()

# The plugin dev kit: `cmake --install <build> --component devkit`.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ZmDevKit.cmake)

# The dev kit used as an author would: installed to a prefix of its own, the
# template built against that alone, then (not on Windows) loaded by zm-core.
# The plugin builds get this build's generator, compiler and package locations,
# and nothing that points into this tree.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    set(_devkit_args "-G${CMAKE_GENERATOR}" "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}")
    foreach(_var CMAKE_TOOLCHAIN_FILE VCPKG_TARGET_TRIPLET CMAKE_OSX_SYSROOT CMAKE_MAKE_PROGRAM nlohmann_json_DIR)
        if(${_var})
            list(APPEND _devkit_args "-D${_var}=${${_var}}")
        endif()
    endforeach()
    add_test(NAME DevKitTemplateTest
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration/devkit_template.py
                     ${CMAKE_BINARY_DIR} ${CMAKE_SOURCE_DIR} ${CMAKE_COMMAND} $<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,Release>
                     ${_devkit_args})
    set_tests_properties(DevKitTemplateTest PROPERTIES TIMEOUT 600)
endif()

# ========================================
# BENCHMARKS (optional)
# ========================================
# Decode/detect CPU-vs-GPU benchmark (bench/). Off by default; turn on with
# -DZM_BUILD_BENCH=ON (needs ONNXRUNTIME_ROOT; CUDA paths need -DZM_WITH_CUDA=ON).
option(ZM_BUILD_BENCH "Build the decode/detect performance benchmark" OFF)
if(ZM_BUILD_BENCH)
    add_subdirectory(bench)
endif()
