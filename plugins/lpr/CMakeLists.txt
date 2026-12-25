cmake_minimum_required(VERSION 3.16)
project(lpr LANGUAGES CXX)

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

set(LPR_SOURCES lpr.cpp engine.cpp pass_log.cpp plate_models.cpp)

# Build a single plugin with the correct extension for the OS
if(APPLE)
    add_library(lpr SHARED ${LPR_SOURCES})
else()
    add_library(lpr MODULE ${LPR_SOURCES})
endif()

target_include_directories(lpr PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${ORT_INCLUDE}
)

target_link_libraries(lpr PRIVATE
    zmcore
    nlohmann_json::nlohmann_json
    ${ORT_LIB}
)

set_target_properties(lpr PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    OUTPUT_NAME "lpr"
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)

target_compile_options(lpr PRIVATE "-fvisibility=hidden")
if(NOT MSVC)
    target_compile_options(lpr PRIVATE -Wall)
endif()

# JPEG pictures need swscale as well as the parent's FFmpeg libraries.
find_package(PkgConfig REQUIRED)
pkg_check_modules(SWSCALE REQUIRED libswscale)
function(zm_lpr_jpeg target)
    target_include_directories(${target} PRIVATE ${ZM_FFMPEG_INCLUDES} ${SWSCALE_INCLUDE_DIRS})
    target_link_directories(${target} PRIVATE ${ZM_FFMPEG_LIBDIRS} ${SWSCALE_LIBRARY_DIRS})
    target_link_libraries(${target} PRIVATE ${ZM_FFMPEG_LIBS} ${SWSCALE_LIBRARIES})
endfunction()

zm_lpr_jpeg(lpr)

# Unit tests. The parts that need no model are header-only.
function(zm_lpr_test target name)
    add_executable(${target} tests/${target}.cpp ${ARGN})
    target_include_directories(${target} PRIVATE ${CMAKE_SOURCE_DIR}/core/include)
    target_link_libraries(${target} PRIVATE GTest::gtest_main nlohmann_json::nlohmann_json)
    set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    if(NOT MSVC)
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME ${name} COMMAND $<TARGET_FILE:${target}>)
endfunction()
zm_lpr_test(test_plate_text LprPlateTextTest)
zm_lpr_test(test_plate_vote LprPlateVoteTest)
zm_lpr_test(test_visit_book LprVisitBookTest)
zm_lpr_test(test_image_ops LprImageOpsTest)
zm_lpr_test(test_plate_models LprPlateModelsTest plate_models.cpp)
target_include_directories(test_plate_models PRIVATE ${ORT_INCLUDE})
target_link_libraries(test_plate_models PRIVATE zmcore ${ORT_LIB})
zm_deploy_onnxruntime(test_plate_models)
zm_lpr_test(test_pass_log LprPassLogTest pass_log.cpp)
zm_lpr_jpeg(test_pass_log)
zm_lpr_test(test_engine LprEngineTest engine.cpp pass_log.cpp)
zm_lpr_jpeg(test_engine)
zm_lpr_test(test_lpr_plugin LprPluginTest ${LPR_SOURCES})
zm_lpr_jpeg(test_lpr_plugin)
target_include_directories(test_lpr_plugin PRIVATE ${ORT_INCLUDE})
target_link_libraries(test_lpr_plugin PRIVATE zmcore ${ORT_LIB})
zm_deploy_onnxruntime(test_lpr_plugin)

# Windows: ONNX Runtime's DLLs beside the plugin (see plugins/CMakeLists.txt).
zm_deploy_onnxruntime(lpr)
