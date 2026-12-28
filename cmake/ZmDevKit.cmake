# Install rules for the plugin dev kit: everything an author needs to build a
# plugin outside this tree, and nothing that depends on how zm-next was built.
#
#   cmake --install build --prefix /usr --component devkit
#
#   include/zm-next/zm_plugin.h             the plugin interface
#   share/cmake/zm-next/                    find_package(zm-next), zm_plugin()
#   share/zm-next/sdk/plugin_utils.cpp      the zm_plugin_log_* / zm_plugin_publish_* helpers
#   share/zm-next/sdk/check_plugin_schemas.py
#   share/zm-next/sdk/template/             a plugin to copy and start from
#   share/zm-next/sdk/README.md             the guide (sdk/README.md here)
#
# The helpers ship as source and zm_plugin() compiles them into each plugin. A
# built library would tie an author to this build's compiler and flags (Release
# here is -march=native -flto).
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(ZM_DEVKIT_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}/zm-next")
set(ZM_DEVKIT_DATADIR "${CMAKE_INSTALL_DATADIR}/zm-next/sdk")
# Under share, not the library folder: these files are the same on every
# machine, and the library folder is lib on some systems and lib64 on others.
set(ZM_DEVKIT_CMAKEDIR "${CMAKE_INSTALL_DATADIR}/cmake/zm-next")

configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/zm-nextConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/devkit/zm-nextConfig.cmake"
    INSTALL_DESTINATION "${ZM_DEVKIT_CMAKEDIR}"
    PATH_VARS ZM_DEVKIT_INCLUDEDIR ZM_DEVKIT_DATADIR)
# The same files serve every machine, and what a plugin has to match is the
# plugin ABI, which zm-core checks when it lists the folder.
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/devkit/zm-nextConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}" COMPATIBILITY AnyNewerVersion ARCH_INDEPENDENT)

install(FILES "${PROJECT_SOURCE_DIR}/core/include/zm_plugin.h"
        DESTINATION "${ZM_DEVKIT_INCLUDEDIR}" COMPONENT devkit)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/devkit/zm-nextConfig.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/devkit/zm-nextConfigVersion.cmake"
              "${CMAKE_CURRENT_LIST_DIR}/ZmPlugin.cmake"
        DESTINATION "${ZM_DEVKIT_CMAKEDIR}" COMPONENT devkit)
install(FILES "${PROJECT_SOURCE_DIR}/core/src/plugin_utils.cpp"
        DESTINATION "${ZM_DEVKIT_DATADIR}" COMPONENT devkit)
install(PROGRAMS "${PROJECT_SOURCE_DIR}/tools/check_plugin_schemas.py"
        DESTINATION "${ZM_DEVKIT_DATADIR}" COMPONENT devkit)
install(FILES "${PROJECT_SOURCE_DIR}/sdk/README.md"
        DESTINATION "${ZM_DEVKIT_DATADIR}" COMPONENT devkit)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/sdk/template/"
        DESTINATION "${ZM_DEVKIT_DATADIR}/template" COMPONENT devkit)
