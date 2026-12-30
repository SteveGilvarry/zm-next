cmake_minimum_required(VERSION 3.16)
project(zmcore LANGUAGES CXX)

# Core library
# GoogleTest: from vcpkg on Windows (find_package in the top-level CMakeLists), so
# configuring there needs no network; fetched everywhere else.
if(NOT WIN32)
    include(FetchContent)
    FetchContent_Declare(
      googletest
      URL https://github.com/google/googletest/archive/release-1.12.0.zip
    )
    FetchContent_MakeAvailable(googletest)
endif()

find_package(Boost REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.2.0 REQUIRED)

# Canonical per-monitor stream socket wire protocol (byte-compatible with the
# ZoneMinder zmc producer and the zm-api consumer). Dependency-free; shared by
# the core (WorkerLink), the wl_dump tool, and the protocol unit test.
add_library(zm_stream_protocol STATIC src/stream_socket_protocol.cpp)
target_include_directories(zm_stream_protocol PUBLIC include)
target_compile_features(zm_stream_protocol PUBLIC cxx_std_20)
# Warnings are errors on every compiler. MSVC gets /W3 (CMake no longer adds it).
if(MSVC)
    target_compile_options(zm_stream_protocol PRIVATE /W3 /WX)
else()
    target_compile_options(zm_stream_protocol PRIVATE -Wall -Werror)
endif()

add_library(zmcore STATIC
    src/PluginManager.cpp
    src/host_api.cpp
    src/EventBus.cpp
    src/PipelineLoader.cpp
    src/CaptureThread.cpp
    src/StageRunner.cpp
    src/plugin_utils.cpp
    src/WorkerLink.cpp
    src/FrameRates.cpp
    src/WorkerHello.cpp
    src/WorkerConfig.cpp
    src/Redactor.cpp
    src/platform.cpp
)

target_include_directories(zmcore PUBLIC include)

# C++20 and optimization flags
target_compile_features(zmcore PUBLIC cxx_std_20)
# GCC/Clang-only flags. MSVC uses its own defaults (set per-config by CMake) and
# would mis-handle -g/-O0/-march/-flto and flood on /Wall, so gate them out.
if(MSVC)
    target_compile_options(zmcore PRIVATE /W3 /WX)
else()
    target_compile_options(zmcore PRIVATE -Wall -Werror)
    set(CMAKE_CXX_FLAGS_DEBUG "-g -O0")
    # -march=native ties the binaries to this machine's CPU. ZM_PORTABLE leaves
    # it out, for a build that is packaged and run elsewhere.
    if(ZM_PORTABLE)
        set(CMAKE_CXX_FLAGS_RELEASE "-O3 -flto")
    else()
        set(CMAKE_CXX_FLAGS_RELEASE "-O3 -march=native -flto")
    endif()
endif()
target_link_libraries(zmcore PRIVATE Threads::Threads nlohmann_json::nlohmann_json)
# WorkerLink.cpp uses Winsock2 (AF_UNIX socket, WSAPoll, WSASend) on Windows;
# win_identity.cpp reads peer SIDs from process tokens (advapi32).
if(WIN32)
    target_sources(zmcore PRIVATE src/win_identity.cpp)
    target_link_libraries(zmcore PUBLIC ws2_32 advapi32)
endif()
# Canonical stream socket protocol — PUBLIC so consumers of zmcore (WorkerLink
# users) can use the wire types.
target_link_libraries(zmcore PUBLIC zm_stream_protocol)
# PUBLIC: plugins built against zmcore (zones, motion) pick up the Boost include here.
target_include_directories(zmcore PUBLIC ${Boost_INCLUDE_DIRS})

enable_testing()
  
# Unit tests for the alarm state machine (header-only)
add_executable(test_alarm_state tests/test_alarm_state.cpp)
target_include_directories(test_alarm_state PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_alarm_state PRIVATE GTest::gtest_main)
target_compile_features(test_alarm_state PRIVATE cxx_std_20)
add_test(NAME AlarmStateTest COMMAND $<TARGET_FILE:test_alarm_state>)

# Unit tests for the alarm cause summary (header-only)
add_executable(test_alarm_cause tests/test_alarm_cause.cpp)
target_include_directories(test_alarm_cause PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_alarm_cause PRIVATE GTest::gtest_main nlohmann_json::nlohmann_json)
target_compile_features(test_alarm_cause PRIVATE cxx_std_20)
add_test(NAME AlarmCauseTest COMMAND $<TARGET_FILE:test_alarm_cause>)

# Unit tests for EventBus
add_executable(test_eventbus tests/test_eventbus.cpp)
target_link_libraries(test_eventbus PRIVATE zmcore GTest::gtest_main Threads::Threads)
add_test(NAME EventBusTest COMMAND $<TARGET_FILE:test_eventbus>)
  
# Unit tests for PluginManager and hello plugin
add_executable(test_plugin_manager tests/test_plugin_manager.cpp)
# Pass CMake binary directory to test for plugin path resolution
target_compile_definitions(test_plugin_manager PRIVATE TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}")
# libdl is POSIX-only (PluginManager uses LoadLibrary on Windows); link it only there.
target_link_libraries(test_plugin_manager PRIVATE zmcore GTest::gtest_main Threads::Threads)
if(NOT WIN32)
    target_link_libraries(test_plugin_manager PRIVATE ${CMAKE_DL_LIBS})
endif()
# bad_abi: a process plugin that says it was built for plugin ABI 99.
foreach(kind input process store bad_abi)
    string(TOUPPER ${kind} type)
    add_library(fixture_${kind} MODULE tests/fixture_plugin.cpp)
    target_include_directories(fixture_${kind} PRIVATE include)
    if(kind STREQUAL "bad_abi")
        target_compile_definitions(fixture_${kind} PRIVATE FIXTURE_TYPE=ZM_PLUGIN_PROCESS FIXTURE_ABI=99)
    else()
        target_compile_definitions(fixture_${kind} PRIVATE FIXTURE_TYPE=ZM_PLUGIN_${type})
    endif()
    target_compile_features(fixture_${kind} PRIVATE cxx_std_17)
    # .dylib on macOS too, like the real plugins.
    set_target_properties(fixture_${kind} PROPERTIES PREFIX "")
    if(APPLE)
        set_target_properties(fixture_${kind} PROPERTIES SUFFIX ".dylib")
    endif()
    add_dependencies(test_plugin_manager fixture_${kind})
endforeach()
target_compile_definitions(test_plugin_manager PRIVATE FIXTURE_DIR="$<TARGET_FILE_DIR:fixture_input>")
add_test(NAME PluginManagerTest COMMAND $<TARGET_FILE:test_plugin_manager>)

add_executable(test_frame_rates tests/test_frame_rates.cpp)
target_link_libraries(test_frame_rates PRIVATE zmcore GTest::gtest_main)
add_test(NAME FrameRatesTest COMMAND $<TARGET_FILE:test_frame_rates>)

# Worker hello: SHA-256 vectors, plugin catalog, secret redaction, describe_plugins
add_executable(test_worker_hello tests/test_worker_hello.cpp)
target_link_libraries(test_worker_hello PRIVATE zmcore nlohmann_json::nlohmann_json GTest::gtest_main Threads::Threads)
add_test(NAME WorkerHelloTest COMMAND $<TARGET_FILE:test_worker_hello>)

# Configure: schema validation, $secret resolution, redaction
add_executable(test_worker_config tests/test_worker_config.cpp)
target_link_libraries(test_worker_config PRIVATE zmcore nlohmann_json::nlohmann_json GTest::gtest_main Threads::Threads)
add_test(NAME WorkerConfigTest COMMAND $<TARGET_FILE:test_worker_config>)

# Unit tests for PipelineLoader
add_executable(test_pipeloader tests/test_pipeloader.cpp)
target_link_libraries(test_pipeloader PRIVATE zmcore GTest::gtest_main Threads::Threads)
add_test(NAME PipelineLoaderTest COMMAND $<TARGET_FILE:test_pipeloader>)

# Unit tests for StageRunner (per-stage threading + drop-queue)
add_executable(test_stagerunner tests/test_stagerunner.cpp)
target_link_libraries(test_stagerunner PRIVATE zmcore GTest::gtest_main Threads::Threads)
add_test(NAME StageRunnerTest COMMAND $<TARGET_FILE:test_stagerunner>)

# Unit tests for the canonical stream socket wire protocol (encode/decode).
add_executable(test_stream_protocol tests/test_stream_protocol.cpp)
target_link_libraries(test_stream_protocol PRIVATE zm_stream_protocol GTest::gtest_main)
add_test(NAME StreamProtocolTest COMMAND $<TARGET_FILE:test_stream_protocol>)

# Unit tests for WorkerLink (the per-monitor worker interface). Links zmcore.
add_executable(test_workerlink tests/test_workerlink.cpp)
target_link_libraries(test_workerlink PRIVATE zmcore zm_stream_protocol GTest::gtest_main Threads::Threads)
target_include_directories(test_workerlink PRIVATE ${Boost_INCLUDE_DIRS})
add_test(NAME WorkerLinkTest COMMAND $<TARGET_FILE:test_workerlink>)


