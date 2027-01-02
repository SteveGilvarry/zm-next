cmake_minimum_required(VERSION 3.16)
project(privacy_mask LANGUAGES CXX)

find_package(nlohmann_json REQUIRED)

if(APPLE)
    add_library(privacy_mask SHARED privacy_mask.cpp)
else()
    add_library(privacy_mask MODULE privacy_mask.cpp)
endif()

target_include_directories(privacy_mask PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(privacy_mask PRIVATE
    zmcore
    nlohmann_json::nlohmann_json
)

set_target_properties(privacy_mask PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    OUTPUT_NAME "privacy_mask"
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)

target_compile_options(privacy_mask PRIVATE "-fvisibility=hidden")

# Unit tests for the pure geometry / pixel helpers (no ABI / deps needed).
add_executable(test_mask_util tests/test_mask_util.cpp)
target_link_libraries(test_mask_util PRIVATE GTest::gtest_main)
set_target_properties(test_mask_util PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME PrivacyMaskTest COMMAND $<TARGET_FILE:test_mask_util>)

# Dynamic (detection-driven) masking: rect fills + box store.
add_executable(test_dynamic_mask tests/test_dynamic_mask.cpp)
target_include_directories(test_dynamic_mask PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_dynamic_mask PRIVATE GTest::gtest_main)
set_target_properties(test_dynamic_mask PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME PrivacyDynamicMaskTest COMMAND $<TARGET_FILE:test_dynamic_mask>)

add_executable(test_frame_size tests/test_frame_size.cpp)
target_include_directories(test_frame_size PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_frame_size PRIVATE GTest::gtest_main)
set_target_properties(test_frame_size PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME PrivacyFrameSizeTest COMMAND $<TARGET_FILE:test_frame_size>)

# A malformed mask refuses to start.
add_executable(test_mask_start tests/test_mask_start.cpp)
target_include_directories(test_mask_start PRIVATE ${CMAKE_SOURCE_DIR}/core/include)
target_compile_definitions(test_mask_start PRIVATE TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}")
target_link_libraries(test_mask_start PRIVATE GTest::gtest_main ${CMAKE_DL_LIBS})
set_target_properties(test_mask_start PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_dependencies(test_mask_start privacy_mask)
add_test(NAME PrivacyMaskStartTest COMMAND $<TARGET_FILE:test_mask_start>)

# Masking a recording by a plan.
add_executable(test_mask_plan tests/test_mask_plan.cpp)
target_include_directories(test_mask_plan PRIVATE ${CMAKE_SOURCE_DIR}/core/include)
target_compile_definitions(test_mask_plan PRIVATE TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}")
target_link_libraries(test_mask_plan PRIVATE GTest::gtest_main ${CMAKE_DL_LIBS})
set_target_properties(test_mask_plan PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_dependencies(test_mask_plan privacy_mask)
add_test(NAME PrivacyMaskPlanTest COMMAND $<TARGET_FILE:test_mask_plan>)
