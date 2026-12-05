project(test_capture_rtsp_multi LANGUAGES CXX)

# Create test executable
add_executable(test_capture_rtsp_multi test_capture_rtsp_multi.cpp)

# Set C++ standard
set_property(TARGET test_capture_rtsp_multi PROPERTY CXX_STANDARD 17)
set_property(TARGET test_capture_rtsp_multi PROPERTY CXX_STANDARD_REQUIRED ON)

# Include directories
target_include_directories(test_capture_rtsp_multi PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/plugins/capture_rtsp_multi
    ${ZM_FFMPEG_INCLUDES}
)

# Link libraries. FFmpeg is linked so the test can call av_log() itself after
# the plugin is unloaded (LogCallbackRemovedOnStop).
target_link_directories(test_capture_rtsp_multi PRIVATE ${ZM_FFMPEG_LIBDIRS})
target_link_libraries(test_capture_rtsp_multi 
    gtest 
    gtest_main
    ${ZM_FFMPEG_LIBS}
    ${CMAKE_DL_LIBS}  # For dlopen/dlsym
)

# Add test to CTest
add_test(
    NAME CaptureRtspMultiTest
    COMMAND test_capture_rtsp_multi
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# Make sure the plugin is built before running tests
add_dependencies(test_capture_rtsp_multi capture_rtsp_multi)

# URL credential join/redaction (pure header).
add_executable(test_url_credentials test_url_credentials.cpp)
set_property(TARGET test_url_credentials PROPERTY CXX_STANDARD 17)
target_include_directories(test_url_credentials PRIVATE ${CMAKE_SOURCE_DIR}/plugins/capture_rtsp_multi ${CMAKE_SOURCE_DIR}/core/include)
target_link_libraries(test_url_credentials gtest gtest_main)
add_test(NAME CaptureUrlCredentialsTest COMMAND test_url_credentials)

# Reconnect backoff + health event policy (pure header).
add_executable(test_reconnect_policy test_reconnect_policy.cpp)
set_property(TARGET test_reconnect_policy PROPERTY CXX_STANDARD 17)
target_include_directories(test_reconnect_policy PRIVATE ${CMAKE_SOURCE_DIR}/plugins/capture_rtsp_multi)
target_link_libraries(test_reconnect_policy gtest gtest_main)
add_test(NAME CaptureReconnectPolicyTest COMMAND test_reconnect_policy)
