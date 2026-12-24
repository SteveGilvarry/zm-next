cmake_minimum_required(VERSION 3.16)
project(test_decode_ffmpeg LANGUAGES CXX)

find_package(Threads REQUIRED)
add_executable(test_decode test_decode.cpp)
target_compile_definitions(test_decode PRIVATE
    TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}"
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(test_decode PRIVATE zmcore GTest::gtest_main Threads::Threads)
# The interleaved-streams test encodes its own clips with libavcodec's mpeg4 encoder.
target_include_directories(test_decode PRIVATE ${ZM_FFMPEG_INCLUDES})
target_link_directories(test_decode PRIVATE ${ZM_FFMPEG_LIBDIRS})
target_link_libraries(test_decode PRIVATE ${ZM_FFMPEG_LIBS})
# test_decode dlopen's the plugin via the dl_compat shim (libdl on POSIX only).
target_include_directories(test_decode PRIVATE ${CMAKE_SOURCE_DIR}/core/include)
if(NOT WIN32)
    target_link_libraries(test_decode PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME DecodeFfmpegTest COMMAND $<TARGET_FILE:test_decode>)

# NVDEC surface hand-off (needs an NVIDIA GPU; skips without one).
if(ZM_WITH_CUDA)
    add_executable(test_decode_cuda test_decode_cuda.cpp)
    target_compile_definitions(test_decode_cuda PRIVATE
        TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}"
        TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
    target_include_directories(test_decode_cuda PRIVATE ${ZM_FFMPEG_INCLUDES} ${CMAKE_SOURCE_DIR}/core/include)
    target_link_directories(test_decode_cuda PRIVATE ${ZM_FFMPEG_LIBDIRS})
    target_link_libraries(test_decode_cuda PRIVATE
        GTest::gtest_main Threads::Threads CUDA::cuda_driver ${ZM_FFMPEG_LIBS} ${CMAKE_DL_LIBS})
    add_dependencies(test_decode_cuda decode_ffmpeg)
    add_test(NAME DecodeFfmpegCudaTest COMMAND $<TARGET_FILE:test_decode_cuda>)
endif()
