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

if(NOT DEFINED ZM_PLUGIN_HEADER)
    set(ZM_PLUGIN_HEADER "${CMAKE_CURRENT_LIST_DIR}/../core/include/zm_plugin.h")
endif()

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
