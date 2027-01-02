cmake_minimum_required(VERSION 3.16)
project(alert_policy LANGUAGES CXX)

find_package(nlohmann_json REQUIRED)

if(APPLE)
    add_library(alert_policy SHARED alert_policy.cpp)
else()
    add_library(alert_policy MODULE alert_policy.cpp)
endif()

target_include_directories(alert_policy PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(alert_policy PRIVATE zmcore nlohmann_json::nlohmann_json)

set_target_properties(alert_policy PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    OUTPUT_NAME "alert_policy"
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON)

target_compile_options(alert_policy PRIVATE "-fvisibility=hidden")

# Loads tracker, alert_policy and analytics_rules and checks each keeps the
# detector's frame_w/frame_h on the boxes it passes on.
add_executable(test_box_frame_size tests/test_box_frame_size.cpp)
target_compile_definitions(test_box_frame_size PRIVATE TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}")
target_include_directories(test_box_frame_size PRIVATE ${CMAKE_SOURCE_DIR}/core/include)
target_link_libraries(test_box_frame_size PRIVATE zmcore nlohmann_json::nlohmann_json GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(test_box_frame_size PRIVATE ${CMAKE_DL_LIBS})
endif()
set_target_properties(test_box_frame_size PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_dependencies(test_box_frame_size alert_policy tracker analytics_rules)
add_test(NAME BoxFrameSizeTest COMMAND $<TARGET_FILE:test_box_frame_size>)

# What the readers of detections do with an object the detector isn't sure of yet.
add_executable(test_tentative tests/test_tentative.cpp)
target_compile_definitions(test_tentative PRIVATE TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}")
target_include_directories(test_tentative PRIVATE ${CMAKE_SOURCE_DIR}/core/include)
target_link_libraries(test_tentative PRIVATE zmcore nlohmann_json::nlohmann_json GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(test_tentative PRIVATE ${CMAKE_DL_LIBS})
endif()
set_target_properties(test_tentative PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_dependencies(test_tentative alert_policy tracker analytics_rules store_snapshot)
add_test(NAME TentativeReadersTest COMMAND $<TARGET_FILE:test_tentative>)
