cmake_minimum_required(VERSION 3.16)
project(analytics_rules LANGUAGES CXX)

find_package(nlohmann_json REQUIRED)

if(APPLE)
    add_library(analytics_rules SHARED analytics_rules.cpp)
else()
    add_library(analytics_rules MODULE analytics_rules.cpp)
endif()

target_include_directories(analytics_rules PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(analytics_rules PRIVATE
    zmcore
    nlohmann_json::nlohmann_json
)

set_target_properties(analytics_rules PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    OUTPUT_NAME "analytics_rules"
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)

target_compile_options(analytics_rules PRIVATE "-fvisibility=hidden")

# Unit tests for the pure geometry / rule-state helpers (no ABI needed).
add_executable(test_geometry tests/test_geometry.cpp)
target_include_directories(test_geometry PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_geometry PRIVATE GTest::gtest_main)
set_target_properties(test_geometry PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME AnalyticsRulesTest COMMAND $<TARGET_FILE:test_geometry>)

# Pose-based fall / person-down heuristic (pure header, no ABI).
add_executable(test_fall tests/test_fall.cpp)
target_include_directories(test_fall PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_fall PRIVATE GTest::gtest_main)
set_target_properties(test_fall PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME AnalyticsFallTest COMMAND $<TARGET_FILE:test_fall>)

# The sound rule through the built plugin: sounds and tracked people in, alarms out.
add_executable(test_sound_rule tests/test_sound_rule.cpp)
target_compile_definitions(test_sound_rule PRIVATE TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}")
target_include_directories(test_sound_rule PRIVATE ${CMAKE_SOURCE_DIR}/core/include)
target_link_libraries(test_sound_rule PRIVATE zmcore nlohmann_json::nlohmann_json GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(test_sound_rule PRIVATE ${CMAKE_DL_LIBS})
endif()
set_target_properties(test_sound_rule PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_dependencies(test_sound_rule analytics_rules)
add_test(NAME AnalyticsSoundRuleTest COMMAND $<TARGET_FILE:test_sound_rule>)
