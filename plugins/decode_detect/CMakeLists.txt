cmake_minimum_required(VERSION 3.16)
project(decode_detect LANGUAGES CXX)

# Fused decode + detect in one synchronous stage. The CPU backend (software decode,
# inference in zm-infer) is always there; CUDA (Linux/NVIDIA) and Metal (Apple) are
# added when enabled. The HwBackend impls + postprocess are reused from ../detect_onnx.
if(WIN32)
    return()   # dlopen of the inner decoder, and zm-infer, are POSIX only
endif()

find_package(nlohmann_json REQUIRED)
find_package(PkgConfig REQUIRED)

# Locate ONNX Runtime (Homebrew on macOS; -DONNXRUNTIME_ROOT on a CUDA box).
if(NOT ONNXRUNTIME_ROOT)
    execute_process(COMMAND brew --prefix onnxruntime
        OUTPUT_VARIABLE ONNXRUNTIME_ROOT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
endif()
find_path(DD_ORT_INCLUDE onnxruntime_cxx_api.h
    PATHS ${ONNXRUNTIME_ROOT}/include/onnxruntime ${ONNXRUNTIME_ROOT}/include REQUIRED)
find_library(DD_ORT_LIB NAMES onnxruntime PATHS ${ONNXRUNTIME_ROOT}/lib REQUIRED)

set(DET ${CMAKE_SOURCE_DIR}/plugins/detect_onnx)

# Common sources: the fused stage + the backend factory (dispatches make_backend).
# SHARED on Apple (so the output is decode_detect.dylib, which the loader resolves);
# MODULE elsewhere — matching the other plugins.
if(APPLE)
    add_library(decode_detect SHARED decode_detect.cpp ${DET}/hw_backend.cpp ${DET}/hw_backend_cpu.cpp)
else()
    add_library(decode_detect MODULE decode_detect.cpp ${DET}/hw_backend.cpp ${DET}/hw_backend_cpu.cpp)
endif()

# GCC does not vectorise the picture conversion (cpu_picture.hpp) while it has to keep
# floating-point exception flags, which nothing here reads. Clang never keeps them.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set_source_files_properties(${DET}/hw_backend_cpu.cpp PROPERTIES COMPILE_OPTIONS "-fno-trapping-math")
endif()

target_include_directories(decode_detect PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include ${CMAKE_SOURCE_DIR}/plugins/common ${DET} ${DD_ORT_INCLUDE} ${ZM_FFMPEG_INCLUDES})
target_compile_definitions(decode_detect PRIVATE ZM_WITH_CPU_BACKEND)
target_link_directories(decode_detect PRIVATE ${ZM_FFMPEG_LIBDIRS})
target_link_libraries(decode_detect PRIVATE
    zmcore nlohmann_json::nlohmann_json zm_infer_remote zm_detect_model ${DD_ORT_LIB} ${ZM_FFMPEG_LIBS} ${CMAKE_DL_LIBS})

# ── CUDA backend (Linux/NVIDIA) ──────────────────────────────────────────────
if(ZM_WITH_CUDA)
    enable_language(CUDA)
    find_package(CUDAToolkit REQUIRED)
    pkg_check_modules(DDAV REQUIRED IMPORTED_TARGET libavutil)
    target_sources(decode_detect PRIVATE
        ${DET}/hw_backend_cuda.cpp ${DET}/detect_cuda.cu ${DET}/detect_cuda.cpp ${DET}/detect_engine.cpp)
    target_link_libraries(decode_detect PRIVATE CUDA::cudart PkgConfig::DDAV)
    set_target_properties(decode_detect PROPERTIES
        CUDA_STANDARD 17 CUDA_ARCHITECTURES "${CMAKE_CUDA_ARCHITECTURES}")
endif()

# ── Metal backend (Apple) ────────────────────────────────────────────────────
if(APPLE AND ZM_WITH_METAL)
    enable_language(OBJCXX)
    target_sources(decode_detect PRIVATE ${DET}/hw_backend_metal.mm)
    set_source_files_properties(${DET}/hw_backend_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_definitions(decode_detect PRIVATE ZM_WITH_METAL)
    target_link_libraries(decode_detect PRIVATE
        "-framework Metal" "-framework CoreVideo" "-framework VideoToolbox"
        "-framework CoreMedia" "-framework Foundation" "-framework QuartzCore")
endif()

set_target_properties(decode_detect PROPERTIES
    PREFIX ""
    OUTPUT_NAME "decode_detect"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON)

# Unit tests for the zone geometry (header-only, no backend or GPU needed).
add_executable(test_zone_filter tests/test_zone_filter.cpp)
target_include_directories(test_zone_filter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_zone_filter PRIVATE GTest::gtest_main nlohmann_json::nlohmann_json)
set_target_properties(test_zone_filter PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME DecodeDetectZoneTest COMMAND $<TARGET_FILE:test_zone_filter>)

# Unit tests for the gate's self-tuning (header-only as well).
add_executable(test_gate_tuner tests/test_gate_tuner.cpp)
target_include_directories(test_gate_tuner PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_gate_tuner PRIVATE GTest::gtest_main)
set_target_properties(test_gate_tuner PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME DecodeDetectGateTunerTest COMMAND $<TARGET_FILE:test_gate_tuner>)

# Which detections stay put (header-only as well).
add_executable(test_still_objects tests/test_still_objects.cpp)
target_include_directories(test_still_objects PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_still_objects PRIVATE GTest::gtest_main)
set_target_properties(test_still_objects PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME DecodeDetectStillObjectsTest COMMAND $<TARGET_FILE:test_still_objects>)

# Which detections have been seen often enough to count (header-only as well).
add_executable(test_confirm_objects tests/test_confirm_objects.cpp)
target_include_directories(test_confirm_objects PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_confirm_objects PRIVATE GTest::gtest_main)
set_target_properties(test_confirm_objects PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME DecodeDetectConfirmObjectsTest COMMAND $<TARGET_FILE:test_confirm_objects>)

# Which pictures to look at (header-only as well).
add_executable(test_pace tests/test_pace.cpp)
target_include_directories(test_pace PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_pace PRIVATE GTest::gtest_main)
set_target_properties(test_pace PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME DecodeDetectPaceTest COMMAND $<TARGET_FILE:test_pace>)

# The whole plugin on the CPU backend, with a zm-infer stand-in.
add_executable(test_decode_detect tests/test_decode_detect.cpp)
target_compile_definitions(test_decode_detect PRIVATE
    PLUGIN_FILE="$<TARGET_FILE:decode_detect>" DECODE_FILE="$<TARGET_FILE:decode_ffmpeg>")
target_include_directories(test_decode_detect PRIVATE ${CMAKE_SOURCE_DIR}/core/include ${ZM_FFMPEG_INCLUDES})
target_link_directories(test_decode_detect PRIVATE ${ZM_FFMPEG_LIBDIRS})
target_link_libraries(test_decode_detect PRIVATE zm_infer_remote GTest::gtest_main ${ZM_FFMPEG_LIBS} ${CMAKE_DL_LIBS})
set_target_properties(test_decode_detect PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_dependencies(test_decode_detect decode_detect decode_ffmpeg)
add_test(NAME DecodeDetectPluginTest COMMAND $<TARGET_FILE:test_decode_detect>)
