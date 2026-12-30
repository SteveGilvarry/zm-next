cmake_minimum_required(VERSION 3.16)
project(detect_onnx LANGUAGES CXX)

# Find required dependencies
find_package(nlohmann_json REQUIRED)

# Locate ONNX Runtime. Default to Homebrew (macOS, CPU/CoreML); on a CUDA box
# pass -DONNXRUNTIME_ROOT=/path/to/onnxruntime-gpu. find_library/find_path keep
# this portable across .dylib/.so and include layouts.
if(NOT ONNXRUNTIME_ROOT)
    execute_process(
        COMMAND brew --prefix onnxruntime
        OUTPUT_VARIABLE ONNXRUNTIME_ROOT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
endif()
if(NOT ONNXRUNTIME_ROOT)
    message(FATAL_ERROR "onnxruntime not found. Install via 'brew install onnxruntime' or pass -DONNXRUNTIME_ROOT=...")
endif()
find_path(ORT_INCLUDE onnxruntime_cxx_api.h
    PATHS ${ONNXRUNTIME_ROOT}/include/onnxruntime ${ONNXRUNTIME_ROOT}/include REQUIRED)
find_library(ORT_LIB NAMES onnxruntime PATHS ${ONNXRUNTIME_ROOT}/lib REQUIRED)

# Build a single plugin with the correct extension for the OS
if(APPLE)
    add_library(detect_onnx SHARED detect_onnx.cpp)
else()
    add_library(detect_onnx MODULE detect_onnx.cpp)
endif()

# HwBackend factory — ALWAYS compiled. It dispatches make_backend(kind) to the
# per-accelerator TUs below, each guarded by its own macro. With nothing enabled it
# resolves to nullptr so the plugin still links (CPU fallback).
target_sources(detect_onnx PRIVATE hw_backend.cpp)

# CUDA zero-copy path (Linux/NVIDIA). ZMP_WITH_CUDA is defined globally by the
# top-level CMake when ZM_WITH_CUDA=ON, reaching both the C++ and CUDA sources.
if(ZM_WITH_CUDA)
    enable_language(CUDA)
    target_sources(detect_onnx PRIVATE
        hw_backend_cuda.cpp detect_cuda.cpp detect_cuda.cu detect_engine.cpp)
    target_link_libraries(detect_onnx PRIVATE CUDA::cudart)
    # The CUDA decode/engine TUs use FFmpeg (av_frame_*, hwcontext) to handle
    # NVDEC surfaces. Plugins load RTLD_LOCAL, so the symbols can't be borrowed
    # from decode_ffmpeg at runtime — link avutil/avcodec ourselves or the plugin
    # fails to load with "undefined symbol: av_frame_free".
    target_include_directories(detect_onnx PRIVATE ${ZM_FFMPEG_INCLUDES})
    target_link_directories(detect_onnx PRIVATE ${ZM_FFMPEG_LIBDIRS})
    target_link_libraries(detect_onnx PRIVATE ${ZM_FFMPEG_LIBS})
    set_target_properties(detect_onnx PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
endif()

# ── VAAPI path (AMD / Intel iGPU). OFF by default; needs libva + libavfilter. ──────
# Drives VAAPI VPP through the libavfilter scale_vaapi graph (so it only needs the
# FFmpeg headers + libva at link time, not the raw <va/va.h> ABI). The default
# CUDA-only configure never enters this block, so build/ is unaffected.
option(ZM_WITH_VAAPI "Build the VAAPI (AMD/Intel iGPU) HwBackend" OFF)
if(ZM_WITH_VAAPI)
    pkg_check_modules(LIBVA REQUIRED IMPORTED_TARGET libva)
    # avfilter isn't in the core ZM_FFMPEG_LIBS set (avformat/avcodec/avutil); pull it
    # (and its deps) in via pkg-config for the scale_vaapi VPP graph.
    pkg_check_modules(VAAPI_FFMPEG REQUIRED IMPORTED_TARGET
        libavfilter libavutil libavformat libavcodec)
    target_sources(detect_onnx PRIVATE hw_backend_vaapi.cpp)
    target_link_libraries(detect_onnx PRIVATE PkgConfig::LIBVA PkgConfig::VAAPI_FFMPEG)
    target_compile_definitions(detect_onnx PRIVATE ZM_WITH_VAAPI)
    message(STATUS "ZM_WITH_VAAPI=ON: building VAAPI HwBackend (libva + avfilter)")
endif()

# ── OpenVINO path (Intel iGPU / NPU). OFF by default; same wiring shape as VAAPI. ──
# Stub: needs the OpenVINO runtime (find_package(OpenVINO)). Not present on this box,
# so default-OFF keeps the configure clean.
option(ZM_WITH_OPENVINO "Build the OpenVINO (Intel iGPU/NPU) HwBackend" OFF)
if(ZM_WITH_OPENVINO)
    find_package(OpenVINO REQUIRED)
    # OpenVINO decode interop also leans on FFmpeg's hwcontext (VAAPI/QSV surfaces).
    pkg_check_modules(OV_FFMPEG REQUIRED IMPORTED_TARGET libavutil libavformat libavcodec)
    target_sources(detect_onnx PRIVATE hw_backend_openvino.cpp)
    target_link_libraries(detect_onnx PRIVATE openvino::runtime PkgConfig::OV_FFMPEG)
    target_compile_definitions(detect_onnx PRIVATE ZM_WITH_OPENVINO)
    message(STATUS "ZM_WITH_OPENVINO=ON: building OpenVINO HwBackend")
endif()

# ── Vulkan compute path (AMD/Intel iGPU + discrete AMD). OFF by default. ──────────
# The fully-GPU-resident path validated on the RADV iGPU: VAAPI decode -> Vulkan
# dma_buf import -> compute-shader motion + NV12->CHW preprocess -> ncnn-Vulkan YOLO.
# ncnn ships its own bundled Vulkan, so inference is isolated in vulkan_ncnn_infer.cpp
# (the only TU that includes ncnn) while hw_backend_vulkan.cpp uses the system Vulkan.
option(ZM_WITH_VULKAN "Build the Vulkan compute HwBackend (AMD/Intel iGPU + discrete, ncnn-Vulkan)" OFF)
if(ZM_WITH_VULKAN)
    find_package(Vulkan REQUIRED)
    find_package(ncnn CONFIG REQUIRED)
    pkg_check_modules(VK_VA REQUIRED IMPORTED_TARGET libva libva-drm libavutil)
    target_sources(detect_onnx PRIVATE hw_backend_vulkan.cpp vulkan_ncnn_infer.cpp)
    target_link_libraries(detect_onnx PRIVATE Vulkan::Vulkan ncnn PkgConfig::VK_VA)
    target_compile_definitions(detect_onnx PRIVATE ZM_WITH_VULKAN)
    message(STATUS "ZM_WITH_VULKAN=ON: building Vulkan compute HwBackend (ncnn-Vulkan)")
endif()

# ── DirectML path (Windows / DirectX 12). OFF by default. The lowest-friction GPU
# inference path on Windows: ORT's DirectML EP runs YOLO on any DX12 device
# (Intel Arc/Xe iGPU, AMD, NVIDIA) with no model conversion. The DML provider
# factory ships in the onnxruntime-directml redistributable (dml_provider_factory.h
# in the ORT include dir), so no extra link target is needed beyond ORT itself. ──
option(ZM_WITH_DIRECTML "Build the DirectML (DX12) execution-provider path (Windows)" OFF)
if(ZM_WITH_DIRECTML)
    target_compile_definitions(detect_onnx PRIVATE ZM_WITH_DIRECTML)
    message(STATUS "ZM_WITH_DIRECTML=ON: DirectML EP available (ep=\"dml\")")
endif()

# Windows: ORT's DLLs beside the plugin (see zm_deploy_onnxruntime). detect_onnx
# preloads the DirectML.dll copied here before enabling the DML EP.
if(ZM_WITH_DIRECTML)
    zm_deploy_onnxruntime(detect_onnx DIRECTML OPENVINO)
else()
    zm_deploy_onnxruntime(detect_onnx OPENVINO)
endif()

# ── Metal path (Apple). Objective-C++ .mm — only ever compiled on APPLE so Linux
# never feeds the .mm to the C++ compiler. Gated additionally by ZM_WITH_METAL. ─────
if(APPLE)
    option(ZM_WITH_METAL "Build the Metal/VideoToolbox HwBackend (Apple)" OFF)
    if(ZM_WITH_METAL)
        enable_language(OBJCXX)
        target_sources(detect_onnx PRIVATE hw_backend_metal.mm)
        # The .mm uses ARC for id<MTL*> objects (manual CFRelease for CV*/CF*).
        # Apply -fobjc-arc only to the Objective-C++ source, not the .cpp TUs.
        set_source_files_properties(hw_backend_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_compile_definitions(detect_onnx PRIVATE ZM_WITH_METAL)
        # The .mm holds the VideoToolbox surface via AVFrame (av_frame_clone/free),
        # so it needs the FFmpeg headers + libavutil at link time.
        target_include_directories(detect_onnx PRIVATE ${ZM_FFMPEG_INCLUDES})
        target_link_directories(detect_onnx PRIVATE ${ZM_FFMPEG_LIBDIRS})
        target_link_libraries(detect_onnx PRIVATE ${ZM_FFMPEG_LIBS}
            "-framework Metal" "-framework CoreVideo" "-framework VideoToolbox"
            "-framework CoreMedia" "-framework Foundation" "-framework QuartzCore")
        message(STATUS "ZM_WITH_METAL=ON: building Metal HwBackend (Apple)")
    endif()
endif()

target_include_directories(detect_onnx PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${ORT_INCLUDE}
)

# On Windows, the DirectML/D3D headers drag in <windows.h>, whose min/max macros
# break std::min/std::max in detect_postprocess.hpp. Suppress them globally.
if(WIN32)
    target_compile_definitions(detect_onnx PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

target_link_libraries(detect_onnx PRIVATE
    zmcore
    nlohmann_json::nlohmann_json
    ${ORT_LIB}
)

set_target_properties(detect_onnx PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    OUTPUT_NAME "detect_onnx"
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)

if(NOT MSVC)
    target_compile_options(detect_onnx PRIVATE "-fvisibility=hidden")
endif()

# Shared inference protocol, server and client (no CUDA or ONNX Runtime): linked
# by decode_detect's CUDA backend, the zm-infer daemon and the unit test.
find_package(Threads REQUIRED)
if(WIN32)
    # The protocol code is POSIX sockets and the daemon is Linux + CUDA. Windows
    # gets a client that reports the daemon as unavailable.
    add_library(zm_infer_remote STATIC infer_remote_unavailable.cpp)
else()
    add_library(zm_infer_remote STATIC infer_remote.cpp)
endif()
target_include_directories(zm_infer_remote PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/core/include)
target_link_libraries(zm_infer_remote PUBLIC zm_stream_protocol nlohmann_json::nlohmann_json Threads::Threads)
set_target_properties(zm_infer_remote PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(NOT MSVC)
    target_compile_options(zm_infer_remote PRIVATE -Wall -Werror)
endif()
# What each detector family wants and gives (no ONNX Runtime, CUDA or model needed).
add_library(zm_detect_model STATIC detect_model.cpp)
target_include_directories(zm_detect_model PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(zm_detect_model PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(zm_detect_model PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(NOT MSVC)
    target_compile_options(zm_detect_model PRIVATE -Wall -Werror)
endif()
target_link_libraries(detect_onnx PRIVATE zm_detect_model)

target_link_libraries(detect_onnx PRIVATE zm_infer_remote)  # infer_endpoint works on CPU frames too

if(NOT WIN32)
    add_executable(test_infer_remote tests/test_infer_remote.cpp)
    target_link_libraries(test_infer_remote PRIVATE zm_infer_remote GTest::gtest_main)
    set_target_properties(test_infer_remote PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    add_test(NAME InferRemoteTest COMMAND $<TARGET_FILE:test_infer_remote>)
endif()

# Unit tests for the pure pre/post-processing (no ONNX Runtime needed).
add_executable(test_detect_postprocess tests/test_detect_postprocess.cpp)
target_link_libraries(test_detect_postprocess PRIVATE GTest::gtest_main)
set_target_properties(test_detect_postprocess PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
add_test(NAME DetectOnnxTest COMMAND $<TARGET_FILE:test_detect_postprocess>)

# Every detector family, on small models made for the test (tests/data/make_toy_detectors.py).
add_executable(test_detect_model tests/test_detect_model.cpp)
target_link_libraries(test_detect_model PRIVATE zm_detect_model GTest::gtest_main)
set_target_properties(test_detect_model PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME DetectModelTest COMMAND $<TARGET_FILE:test_detect_model>)

if(NOT WIN32)
    add_executable(test_detect_session tests/test_detect_session.cpp)
    target_include_directories(test_detect_session PRIVATE ${ORT_INCLUDE})
    target_compile_definitions(test_detect_session PRIVATE TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    target_compile_options(test_detect_session PRIVATE -UZMP_WITH_CUDA)
    target_link_libraries(test_detect_session PRIVATE zm_detect_model GTest::gtest_main ${ORT_LIB})
    set_target_properties(test_detect_session PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    add_test(NAME DetectSessionTest COMMAND $<TARGET_FILE:test_detect_session>)
endif()

# The built plugin on the processor. The tracker is there to run behind it.
if(NOT WIN32 AND ZM_ALL_PLUGINS)
    add_executable(test_detect_onnx_plugin tests/test_detect_onnx_plugin.cpp)
    target_compile_definitions(test_detect_onnx_plugin PRIVATE
        TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}" TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    target_include_directories(test_detect_onnx_plugin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/core/include)
    target_link_libraries(test_detect_onnx_plugin PRIVATE nlohmann_json::nlohmann_json GTest::gtest_main ${CMAKE_DL_LIBS})
    set_target_properties(test_detect_onnx_plugin PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    add_dependencies(test_detect_onnx_plugin detect_onnx tracker)
    add_test(NAME DetectOnnxPluginTest COMMAND $<TARGET_FILE:test_detect_onnx_plugin>)
endif()

# Region boxes, surface lifetime and the GPU fault policy, on a fake backend.
add_executable(test_detect_run tests/test_detect_run.cpp)
target_include_directories(test_detect_run PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_detect_run PRIVATE GTest::gtest_main)
set_target_properties(test_detect_run PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME DetectRunTest COMMAND $<TARGET_FILE:test_detect_run>)

# The CPU gate and tensor conversion, and the CPU backend with a zm-infer stand-in.
add_executable(test_cpu_picture tests/test_cpu_picture.cpp)
target_include_directories(test_cpu_picture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_cpu_picture PRIVATE GTest::gtest_main)
set_target_properties(test_cpu_picture PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME DetectCpuPictureTest COMMAND $<TARGET_FILE:test_cpu_picture>)
if(NOT WIN32)
    # Only the CPU backend, whatever else this build has.
    add_executable(test_hw_backend_cpu tests/test_hw_backend_cpu.cpp hw_backend.cpp hw_backend_cpu.cpp)
    target_compile_definitions(test_hw_backend_cpu PRIVATE ZM_WITH_CPU_BACKEND)
    target_compile_options(test_hw_backend_cpu PRIVATE -UZMP_WITH_CUDA)
    target_include_directories(test_hw_backend_cpu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${ZM_FFMPEG_INCLUDES})
    target_link_directories(test_hw_backend_cpu PRIVATE ${ZM_FFMPEG_LIBDIRS})
    target_link_libraries(test_hw_backend_cpu PRIVATE zm_infer_remote GTest::gtest_main ${ZM_FFMPEG_LIBS})
    set_target_properties(test_hw_backend_cpu PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    add_test(NAME DetectCpuBackendTest COMMAND $<TARGET_FILE:test_hw_backend_cpu>)
endif()

# CUDA preprocessing vs ONNX Runtime ordering (needs an NVIDIA GPU; skips without one).
if(ZM_WITH_CUDA)
    add_executable(test_cuda_sync tests/test_cuda_sync.cpp detect_cuda.cpp detect_cuda.cu detect_engine.cpp)
    target_include_directories(test_cuda_sync PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${ORT_INCLUDE})
    target_compile_definitions(test_cuda_sync PRIVATE TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    target_link_libraries(test_cuda_sync PRIVATE zm_detect_model GTest::gtest_main CUDA::cudart ${ORT_LIB} Threads::Threads)
    set_target_properties(test_cuda_sync PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
    add_test(NAME DetectCudaSyncTest COMMAND $<TARGET_FILE:test_cuda_sync>)
endif()
