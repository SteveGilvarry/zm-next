cmake_minimum_required(VERSION 3.16)
project(recognize_face LANGUAGES CXX)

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
    add_library(recognize_face SHARED recognize_face.cpp)
else()
    add_library(recognize_face MODULE recognize_face.cpp)
endif()

target_include_directories(recognize_face PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/plugins/detect_onnx
    ${ORT_INCLUDE}
)

target_link_libraries(recognize_face PRIVATE
    zmcore
    nlohmann_json::nlohmann_json
    ${ORT_LIB}
)

set_target_properties(recognize_face PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    OUTPUT_NAME "recognize_face"
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)

target_compile_options(recognize_face PRIVATE "-fvisibility=hidden")

# Unit tests for the pure matching/crop helpers (no ONNX Runtime needed).
add_executable(test_face_match tests/test_face_match.cpp)
target_link_libraries(test_face_match PRIVATE GTest::gtest_main)
set_target_properties(test_face_match PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
add_test(NAME RecognizeFaceTest COMMAND $<TARGET_FILE:test_face_match>)

# Windows: ONNX Runtime's DLLs beside the plugin (see plugins/CMakeLists.txt).
zm_deploy_onnxruntime(recognize_face)
