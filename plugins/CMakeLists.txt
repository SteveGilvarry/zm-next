cmake_minimum_required(VERSION 3.16)
project(plugins)

# zm_add_plugin(<kind>): build plugins/<kind>, copy its <kind>.schema.json (if
# any) next to the built library and write the folder's plugin.json. The worker
# lists the folders that have a plugin.json, for its hello, configure and the
# describe_plugins command (docs/Worker_Control_Protocol.md). A plugin.json left
# in the build tree by a kind this configuration no longer builds is deleted
# below, so a stale library is never advertised.
# zm_deploy_onnxruntime(<target> [DIRECTML] [OPENVINO]): on Windows, copy ONNX
# Runtime's DLLs (and DirectML.dll, which ORT delay-loads) next to a plugin that
# links ORT. OPENVINO also copies the OpenVINO EP and runtime when ONNXRUNTIME_ROOT
# has them (packaging/windows/fetch-onnxruntime.ps1 -OpenVINO); ORT loads the EP
# from the plugin's folder when ep "openvino" is asked for.
# zm_dlopen resolves a plugin's dependencies from its own folder; vcpkg only
# deploys DLLs it installed, and ORT comes from ONNXRUNTIME_ROOT. Without the copy
# Windows loads the inbox System32 onnxruntime.dll, an older ORT without this
# build's API version, and the plugin crashes. No-op elsewhere.
function(zm_deploy_onnxruntime target)
    if(NOT WIN32)
        return()
    endif()
    cmake_parse_arguments(ARG "DIRECTML;OPENVINO" "" "" ${ARGN})
    set(_dlls onnxruntime.dll onnxruntime_providers_shared.dll)
    if(ARG_DIRECTML)
        list(APPEND _dlls DirectML.dll)
    endif()
    foreach(_dll ${_dlls})
        set(_src "")
        foreach(_dir bin lib)   # redistributable zips use bin\, the NuGet layout lib\
            if(NOT _src AND EXISTS "${ONNXRUNTIME_ROOT}/${_dir}/${_dll}")
                set(_src "${ONNXRUNTIME_ROOT}/${_dir}/${_dll}")
            endif()
        endforeach()
        if(_src)
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_src}" "$<TARGET_FILE_DIR:${target}>")
        elseif(NOT _dll STREQUAL "onnxruntime_providers_shared.dll")
            message(WARNING "${target}: no ${_dll} under ${ONNXRUNTIME_ROOT}/bin or /lib; "
                            "Windows will load whatever ${_dll} it finds")
        endif()
    endforeach()
    if(ARG_OPENVINO)
        file(GLOB _ov LIST_DIRECTORIES false
             "${ONNXRUNTIME_ROOT}/lib/onnxruntime_providers_openvino.dll"
             "${ONNXRUNTIME_ROOT}/lib/openvino*.dll" "${ONNXRUNTIME_ROOT}/lib/tbb*.dll")
        list(FILTER _ov EXCLUDE REGEX "_debug\\.dll$")
        if(_ov)
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_ov} "$<TARGET_FILE_DIR:${target}>")
            message(STATUS "${target}: OpenVINO EP deployed from ${ONNXRUNTIME_ROOT}/lib")
        endif()
    endif()
endfunction()

# It also writes the folder's plugin.json (cmake/ZmPlugin.cmake): what zm-core
# reads to list the plugin. The version is the schema's x-plugin-version, or the
# zm-next version for a plugin without a schema. Extra arguments go to
# zm_write_plugin_json, e.g. zm_add_plugin(decode_detect REQUIRES decode_ffmpeg).
include(${CMAKE_SOURCE_DIR}/cmake/ZmPlugin.cmake)
set(ZM_PLUGIN_KINDS "")
macro(zm_add_plugin kind)
    add_subdirectory(${kind})
    list(APPEND ZM_PLUGIN_KINDS ${kind})
    set(_zm_schema "${CMAKE_CURRENT_SOURCE_DIR}/${kind}/${kind}.schema.json")
    if(EXISTS "${_zm_schema}")
        configure_file("${_zm_schema}" "${CMAKE_CURRENT_BINARY_DIR}/${kind}/${kind}.schema.json" COPYONLY)
        install(FILES "${_zm_schema}" DESTINATION lib/zm/plugins/${kind})
        set(_zm_version SCHEMA "${_zm_schema}")
    else()
        set(_zm_version VERSION "${CMAKE_PROJECT_VERSION}")
    endif()
    # A plugin that builds nothing on this platform (decode_detect on Windows)
    # has no library, so it gets no plugin.json either.
    if(TARGET ${kind})
        zm_write_plugin_json(${kind} DIR "${CMAKE_CURRENT_BINARY_DIR}/${kind}" ${_zm_version}
                             VENDOR "zm-next" INSTALL_DESTINATION lib/zm/plugins/${kind} ${ARGN})
    else()
        file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/${kind}/plugin.json")
    endif()
endmacro()

# Every platform builds the full set. -DZM_ALL_PLUGINS=OFF builds only the subset
# below (capture -> decode -> motion -> detect, plus hello for the PluginManager
# test), which needs fewer dependencies (no mosquitto, curl or Boost.Geometry).
option(ZM_ALL_PLUGINS "Build the full plugin set, not just the minimal subset" ON)

zm_add_plugin(hello)
zm_add_plugin(decode_ffmpeg)
zm_add_plugin(motion_pixel_diff)
zm_add_plugin(capture_file)
zm_add_plugin(detect_onnx)

if(ZM_ALL_PLUGINS)
    zm_add_plugin(capture_rtsp_multi)
    zm_add_plugin(decode_detect REQUIRES decode_ffmpeg)
    zm_add_plugin(encode_ffmpeg)
    zm_add_plugin(privacy_mask)
    zm_add_plugin(overlay)
    zm_add_plugin(zones)
    zm_add_plugin(store)
    zm_add_plugin(motion_gate)
    zm_add_plugin(detect_openvocab)
    zm_add_plugin(detect_pose)
    zm_add_plugin(detect_seg)
    zm_add_plugin(recognize_face)
    zm_add_plugin(lpr)
    zm_add_plugin(tracker)
    zm_add_plugin(analytics_rules)
    zm_add_plugin(vehicle_speed)
    zm_add_plugin(alert_policy)
    zm_add_plugin(audio_detect)
    zm_add_plugin(describe_vlm)
    zm_add_plugin(llm_event_review)
    zm_add_plugin(output_mqtt)
    zm_add_plugin(output_webhook)
    zm_add_plugin(store_snapshot)
    zm_add_plugin(review_export)
endif()

# manifest.json: the zm-next version, and the plugin kinds this build produces in build order.
# zm-core no longer reads it (it scans the plugin.json files); zm-api up to 3.0.0-alpha.3 does.
set(_zm_manifest_entries "")
foreach(kind IN LISTS ZM_PLUGIN_KINDS)
    list(APPEND _zm_manifest_entries "    {\"kind\": \"${kind}\"}")
endforeach()
list(JOIN _zm_manifest_entries ",\n" _zm_manifest_body)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/manifest.json" "{\n  \"version\": \"${CMAKE_PROJECT_VERSION}\",\n  \"plugins\": [\n${_zm_manifest_body}\n  ]\n}\n")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/manifest.json" DESTINATION lib/zm/plugins)

# A folder this configuration doesn't build (ZM_ALL_PLUGINS turned off, a plugin
# removed) must not stay listed.
file(GLOB _zm_plugin_jsons "${CMAKE_CURRENT_BINARY_DIR}/*/plugin.json")
foreach(_zm_json IN LISTS _zm_plugin_jsons)
    get_filename_component(_zm_dir "${_zm_json}" DIRECTORY)
    get_filename_component(_zm_kind "${_zm_dir}" NAME)
    if(NOT _zm_kind IN_LIST ZM_PLUGIN_KINDS)
        file(REMOVE "${_zm_json}")
    endif()
endforeach()

# Schemas must match the plugin source both ways (tools/check_plugin_schemas.py).
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME PluginSchemaCheck
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/check_plugin_schemas.py
                     --manifest ${CMAKE_CURRENT_BINARY_DIR}/manifest.json --version ${CMAKE_PROJECT_VERSION}
                     --plugins-dir ${CMAKE_CURRENT_BINARY_DIR})
endif()

# The vehicle_speed calibration page repeats the plugin's road fit in JavaScript.
find_program(NODE_EXECUTABLE node)
if(NODE_EXECUTABLE)
    add_test(NAME SpeedCalibrationPageTest
             COMMAND ${NODE_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/test_speed_calibration.mjs)
endif()

# Shared header-only helpers in plugins/common (no library to build, tests only).
find_package(nlohmann_json REQUIRED)
add_executable(test_on_demand common/tests/test_on_demand.cpp)
target_include_directories(test_on_demand PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(test_on_demand PRIVATE GTest::gtest_main nlohmann_json::nlohmann_json)
set_target_properties(test_on_demand PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME OnDemandCommandTest COMMAND $<TARGET_FILE:test_on_demand>)

add_executable(test_stream_choice common/tests/test_stream_choice.cpp)
target_include_directories(test_stream_choice PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(test_stream_choice PRIVATE GTest::gtest_main)
set_target_properties(test_stream_choice PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME StreamChoiceTest COMMAND $<TARGET_FILE:test_stream_choice>)

# The vision model client shared by describe_vlm and llm_event_review.
add_executable(test_vision_format common/tests/test_vision_format.cpp)
target_include_directories(test_vision_format PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(test_vision_format PRIVATE GTest::gtest_main nlohmann_json::nlohmann_json)
set_target_properties(test_vision_format PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME VisionFormatTest COMMAND $<TARGET_FILE:test_vision_format>)

if(ZM_ALL_PLUGINS AND NOT WIN32)   # the fake server uses POSIX sockets
    add_executable(test_vision_provider common/tests/test_vision_provider.cpp)
    zm_link_system_curl(test_vision_provider)
    add_executable(test_vision_plugins common/tests/test_vision_plugins.cpp)
    target_compile_definitions(test_vision_plugins PRIVATE TEST_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}")
    target_link_libraries(test_vision_plugins PRIVATE ${CMAKE_DL_LIBS})
    add_dependencies(test_vision_plugins describe_vlm llm_event_review)
    foreach(_test test_vision_provider test_vision_plugins)
        target_include_directories(${_test} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/common ${CMAKE_SOURCE_DIR}/core/include)
        target_link_libraries(${_test} PRIVATE zmcore GTest::gtest_main nlohmann_json::nlohmann_json)
        set_target_properties(${_test} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    endforeach()
    add_test(NAME VisionProviderTest COMMAND $<TARGET_FILE:test_vision_provider>)
    add_test(NAME VisionPluginsTest COMMAND $<TARGET_FILE:test_vision_plugins>)
endif()
