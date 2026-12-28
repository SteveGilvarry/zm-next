# zm_write_plugin_json(<kind> DIR <dir> [VERSION <v>] [SCHEMA <file>]
#                      [REQUIRES <kind>...] [VENDOR <text>] [ZM_NEXT_MIN <v>]
#                      [INSTALL_DESTINATION <dir>])
#
# Writes <dir>/plugin.json, the file that makes a plugin folder a unit zm-core
# will list and load (docs/Worker_Control_Protocol.md, "Plugin folders"):
#
#   {"kind": "tracker", "version": "1.0.0", "plugin_abi": 1, "vendor": "zm-next"}
#
# VERSION is the plugin's own version. With SCHEMA and no VERSION it is the
# schema's "x-plugin-version", so the number has one source.
# plugin_abi comes from ZM_PLUGIN_ABI_VERSION in the zm_plugin.h this build uses
# (ZM_PLUGIN_HEADER, set below for the zm-next tree).
# REQUIRES names other plugin kinds this one loads itself. zm-core lists a plugin
# only when every kind it requires is installed.
# ZM_NEXT_MIN is the oldest zm-next the plugin works with.
# INSTALL_DESTINATION, when given, also installs the file there.
cmake_minimum_required(VERSION 3.19)   # string(JSON)

# Where the pieces are. These are the places in the zm-next tree; the installed
# dev kit's zm-nextConfig.cmake sets all three before it includes this file.
if(NOT DEFINED ZM_PLUGIN_HEADER)
    set(ZM_PLUGIN_HEADER "${CMAKE_CURRENT_LIST_DIR}/../core/include/zm_plugin.h")
endif()
if(NOT DEFINED ZM_PLUGIN_HELPER_SOURCE)
    set(ZM_PLUGIN_HELPER_SOURCE "${CMAKE_CURRENT_LIST_DIR}/../core/src/plugin_utils.cpp")
endif()
if(NOT DEFINED ZM_PLUGIN_SCHEMA_CHECKER)
    set(ZM_PLUGIN_SCHEMA_CHECKER "${CMAKE_CURRENT_LIST_DIR}/../tools/check_plugin_schemas.py")
endif()
set(ZM_PLUGIN_INSTALL_DIR "lib/zm-next/plugins-third-party" CACHE STRING
    "Where zm_plugin() installs a plugin's folder, under the install prefix")

function(zm_plugin_abi_version out)
    # Re-run CMake when the header changes, or an ABI bump would leave every
    # plugin.json saying the old number.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ZM_PLUGIN_HEADER}")
    file(STRINGS "${ZM_PLUGIN_HEADER}" _line REGEX "^#define ZM_PLUGIN_ABI_VERSION ")
    string(REGEX MATCH "[0-9]+" _abi "${_line}")
    if(_abi STREQUAL "")
        message(FATAL_ERROR "no ZM_PLUGIN_ABI_VERSION in ${ZM_PLUGIN_HEADER}")
    endif()
    set(${out} "${_abi}" PARENT_SCOPE)
endfunction()

function(zm_write_plugin_json kind)
    cmake_parse_arguments(ARG "" "DIR;VERSION;SCHEMA;VENDOR;ZM_NEXT_MIN;INSTALL_DESTINATION" "REQUIRES" ${ARGN})
    if(NOT ARG_DIR)
        message(FATAL_ERROR "zm_write_plugin_json(${kind}): DIR is required")
    endif()
    if(NOT kind MATCHES "^[a-z0-9_]+$")
        message(FATAL_ERROR "plugin kind '${kind}' must be lower-case letters, digits and _")
    endif()
    if(NOT ARG_VERSION AND ARG_SCHEMA)
        file(READ "${ARG_SCHEMA}" _schema)
        string(JSON ARG_VERSION ERROR_VARIABLE _err GET "${_schema}" "x-plugin-version")
        if(_err)
            message(FATAL_ERROR "${ARG_SCHEMA}: no x-plugin-version (${_err})")
        endif()
        # Re-run CMake when the schema changes, so the version follows it.
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ARG_SCHEMA}")
    endif()
    if(NOT ARG_VERSION)
        message(FATAL_ERROR "zm_write_plugin_json(${kind}): give VERSION or a SCHEMA with x-plugin-version")
    endif()
    zm_plugin_abi_version(_abi)

    set(_json "{}")
    string(JSON _json SET "${_json}" "kind" "\"${kind}\"")
    string(JSON _json SET "${_json}" "version" "\"${ARG_VERSION}\"")
    string(JSON _json SET "${_json}" "plugin_abi" "${_abi}")
    if(ARG_ZM_NEXT_MIN)
        string(JSON _json SET "${_json}" "zm_next_min" "\"${ARG_ZM_NEXT_MIN}\"")
    endif()
    if(ARG_REQUIRES)
        list(TRANSFORM ARG_REQUIRES REPLACE "(.+)" "\"\\1\"" OUTPUT_VARIABLE _quoted)
        list(JOIN _quoted "," _list)
        string(JSON _json SET "${_json}" "requires" "[${_list}]")
    endif()
    if(ARG_VENDOR)
        string(JSON _json SET "${_json}" "vendor" "\"${ARG_VENDOR}\"")
    endif()

    # Written only when it changed, so an unchanged plugin isn't reinstalled.
    set(_file "${ARG_DIR}/plugin.json")
    set(_old "")
    if(EXISTS "${_file}")
        file(READ "${_file}" _old)
    endif()
    if(NOT _old STREQUAL "${_json}\n")
        file(WRITE "${_file}" "${_json}\n")
    endif()
    if(ARG_INSTALL_DESTINATION)
        install(FILES "${_file}" DESTINATION "${ARG_INSTALL_DESTINATION}")
    endif()
endfunction()

# zm_plugin(<kind> SOURCES <file>... [VERSION <v>] [SCHEMA <file>]
#           [REQUIRES <kind>...] [VENDOR <text>] [ZM_NEXT_MIN <v>])
#
# Builds a plugin outside the zm-next tree as a ready plugin folder:
#
#   <build>/<kind>/<kind>.so        (.dylib on macOS, .dll on Windows)
#   <build>/<kind>/plugin.json
#   <build>/<kind>/<kind>.schema.json   with SCHEMA
#
# Copy that folder into plugins-third-party beside zm-core, or `cmake --install`
# it: the folder goes to <prefix>/${ZM_PLUGIN_INSTALL_DIR}/<kind>.
#
# The target is named <kind>; link what the plugin needs to it as usual. It is
# compiled with hidden symbols, so only zm_plugin_init (ZM_PLUGIN_EXPORT) is
# exported, and with the helpers behind zm_plugin_log_* and zm_plugin_publish_*
# built in from source, so the plugin depends on no zm-next library.
# SCHEMA must be named <kind>.schema.json. With a schema, the target
# <kind>_check_schema runs zm-next's schema checker on the plugin's folder.
function(zm_plugin kind)
    cmake_parse_arguments(ARG "" "VERSION;SCHEMA;VENDOR;ZM_NEXT_MIN" "SOURCES;REQUIRES" ${ARGN})
    if(ARG_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "zm_plugin(${kind}): unknown arguments: ${ARG_UNPARSED_ARGUMENTS}")
    endif()
    if(NOT ARG_SOURCES)
        message(FATAL_ERROR "zm_plugin(${kind}): SOURCES is required")
    endif()
    set(_dir "${CMAKE_CURRENT_BINARY_DIR}/${kind}")
    set(_dest "${ZM_PLUGIN_INSTALL_DIR}/${kind}")

    # SHARED on Apple so the file is <kind>.dylib, the name zm-core looks for.
    if(APPLE)
        add_library(${kind} SHARED ${ARG_SOURCES} "${ZM_PLUGIN_HELPER_SOURCE}")
    else()
        add_library(${kind} MODULE ${ARG_SOURCES} "${ZM_PLUGIN_HELPER_SOURCE}")
    endif()
    get_filename_component(_include "${ZM_PLUGIN_HEADER}" DIRECTORY)
    target_include_directories(${kind} PRIVATE "${_include}")
    target_compile_features(${kind} PRIVATE cxx_std_17)
    set_target_properties(${kind} PROPERTIES
        PREFIX "" OUTPUT_NAME "${kind}"
        C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON
        LIBRARY_OUTPUT_DIRECTORY "${_dir}" RUNTIME_OUTPUT_DIRECTORY "${_dir}")
    # A shared library the plugin brings with it is found in the plugin's own
    # folder, built or installed. (Windows looks there without being told.)
    if(APPLE)
        set_target_properties(${kind} PROPERTIES BUILD_RPATH "@loader_path" INSTALL_RPATH "@loader_path")
    elseif(UNIX)
        set_target_properties(${kind} PROPERTIES BUILD_RPATH "\$ORIGIN" INSTALL_RPATH "\$ORIGIN")
    endif()
    # Visual Studio and Xcode would otherwise add a Debug/ or Release/ folder.
    foreach(_config ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER "${_config}" _config)
        set_target_properties(${kind} PROPERTIES
            LIBRARY_OUTPUT_DIRECTORY_${_config} "${_dir}" RUNTIME_OUTPUT_DIRECTORY_${_config} "${_dir}")
    endforeach()
    install(TARGETS ${kind} LIBRARY DESTINATION "${_dest}" RUNTIME DESTINATION "${_dest}")

    set(_json_args DIR "${_dir}" INSTALL_DESTINATION "${_dest}")
    if(ARG_SCHEMA)
        get_filename_component(_schema "${ARG_SCHEMA}" ABSOLUTE)
        get_filename_component(_name "${_schema}" NAME)
        if(NOT _name STREQUAL "${kind}.schema.json")
            message(FATAL_ERROR "zm_plugin(${kind}): the schema must be named ${kind}.schema.json, not ${_name}")
        endif()
        configure_file("${_schema}" "${_dir}/${_name}" COPYONLY)
        install(FILES "${_schema}" DESTINATION "${_dest}")
        if(ARG_VERSION)
            # One source for the number: zm-api shows the schema's, zm-core plugin.json's.
            file(READ "${_schema}" _text)
            string(JSON _schema_version ERROR_VARIABLE _err GET "${_text}" "x-plugin-version")
            if(NOT _err AND NOT _schema_version STREQUAL ARG_VERSION)
                message(FATAL_ERROR "zm_plugin(${kind}): VERSION ${ARG_VERSION} but ${_name} says "
                                    "x-plugin-version ${_schema_version}; leave VERSION out")
            endif()
        endif()
        list(APPEND _json_args SCHEMA "${_schema}")
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND AND EXISTS "${ZM_PLUGIN_SCHEMA_CHECKER}")
            get_filename_component(_schema_dir "${_schema}" DIRECTORY)
            add_custom_target(${kind}_check_schema
                COMMAND ${Python3_EXECUTABLE} "${ZM_PLUGIN_SCHEMA_CHECKER}" --plugin "${_schema_dir}"
                COMMENT "Checking ${_name} against the plugin's source" VERBATIM)
        endif()
    endif()
    foreach(_arg VERSION VENDOR ZM_NEXT_MIN REQUIRES)
        if(ARG_${_arg})
            list(APPEND _json_args ${_arg} ${ARG_${_arg}})
        endif()
    endforeach()
    zm_write_plugin_json(${kind} ${_json_args})
endfunction()

# zm_plugin_package(<kind> MAINTAINER <"Name <email>"> [SUMMARY <text>])
#
# Makes the project's package the plugin's package. Call it once, after
# zm_plugin(), in a project that builds one plugin; then, in the build folder:
#
#   cpack -G DEB        ->  zm-next-plugin-<kind>_<version>_<arch>.deb
#
# The package installs the plugin's folder under
# /usr/${ZM_PLUGIN_INSTALL_DIR} and depends on zm-next-plugin-abi-<n>, which
# the zm-next package provides, so it can't be installed beside a zm-next with
# another plugin ABI. The version is the plugin's own. `cpack -G RPM` carries
# the same requirement.
function(zm_plugin_package kind)
    cmake_parse_arguments(ARG "" "MAINTAINER;SUMMARY" "" ${ARGN})
    if(NOT ARG_MAINTAINER)
        message(FATAL_ERROR "zm_plugin_package(${kind}): MAINTAINER \"Name <email>\" is required")
    endif()
    set(_meta "${CMAKE_CURRENT_BINARY_DIR}/${kind}/plugin.json")
    if(NOT EXISTS "${_meta}")
        message(FATAL_ERROR "zm_plugin_package(${kind}): call zm_plugin(${kind} ...) first")
    endif()
    file(READ "${_meta}" _json)
    string(JSON _version GET "${_json}" "version")
    string(JSON _abi GET "${_json}" "plugin_abi")
    if(NOT ARG_SUMMARY)
        set(ARG_SUMMARY "${kind} plugin for zm-next")
    endif()
    string(REPLACE "_" "-" _name "zm-next-plugin-${kind}")   # no _ in a package name

    set(CPACK_PACKAGE_NAME "${_name}")
    set(CPACK_PACKAGE_VERSION "${_version}")
    set(CPACK_PACKAGE_CONTACT "${ARG_MAINTAINER}")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "${ARG_SUMMARY}")
    set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
    set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
    set(CPACK_DEBIAN_PACKAGE_SECTION "video")
    set(CPACK_DEBIAN_PACKAGE_DEPENDS "zm-next-plugin-abi-${_abi}")
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)   # plus the system libraries it links
    set(CPACK_RPM_FILE_NAME RPM-DEFAULT)
    set(CPACK_RPM_PACKAGE_REQUIRES "zm-next-plugin-abi-${_abi}")
    include(CPack)
endfunction()
