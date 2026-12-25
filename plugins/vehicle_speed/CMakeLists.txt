cmake_minimum_required(VERSION 3.16)
project(vehicle_speed LANGUAGES CXX)

find_package(nlohmann_json REQUIRED)

if(APPLE)
    add_library(vehicle_speed SHARED vehicle_speed.cpp)
else()
    add_library(vehicle_speed MODULE vehicle_speed.cpp)
endif()

target_include_directories(vehicle_speed PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(vehicle_speed PRIVATE
    zmcore
    nlohmann_json::nlohmann_json
)

set_target_properties(vehicle_speed PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    OUTPUT_NAME "vehicle_speed"
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)

target_compile_options(vehicle_speed PRIVATE "-fvisibility=hidden")

# Calibration and speed fit against a simulated camera (pure header, no ABI).
add_executable(test_speed_core tests/test_speed_core.cpp)
target_include_directories(test_speed_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(test_speed_core PRIVATE GTest::gtest_main)
set_target_properties(test_speed_core PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME VehicleSpeedCoreTest COMMAND $<TARGET_FILE:test_speed_core>)

# The built plugin: events in, vehicle_speed events out.
add_executable(test_vehicle_speed_plugin tests/test_plugin.cpp)
target_compile_definitions(test_vehicle_speed_plugin PRIVATE TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}")
target_include_directories(test_vehicle_speed_plugin PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(test_vehicle_speed_plugin PRIVATE zmcore nlohmann_json::nlohmann_json GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(test_vehicle_speed_plugin PRIVATE ${CMAKE_DL_LIBS})
endif()
set_target_properties(test_vehicle_speed_plugin PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_dependencies(test_vehicle_speed_plugin vehicle_speed)
add_test(NAME VehicleSpeedPluginTest COMMAND $<TARGET_FILE:test_vehicle_speed_plugin>)
