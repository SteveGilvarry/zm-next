# A zm-next plugin built outside the zm-next tree. Copy this folder, rename
# example_tally everywhere (the folder, the files and the kind are one name,
# lower-case letters, digits and _), and build:
#
#   cmake -B build -DCMAKE_PREFIX_PATH=/usr      # wherever the dev kit is installed
#   cmake --build build
#
# build/example_tally/ is then a complete plugin folder. ../README.md has the rest.
cmake_minimum_required(VERSION 3.19)
project(example_tally LANGUAGES CXX)

find_package(zm-next 0.2 REQUIRED)
find_package(nlohmann_json REQUIRED)

# The version comes from the schema's x-plugin-version.
zm_plugin(example_tally
    SOURCES example_tally.cpp
    SCHEMA  example_tally.schema.json
    VENDOR  "Your name here")
target_link_libraries(example_tally PRIVATE nlohmann_json::nlohmann_json)

# `cpack -G DEB` in the build folder then makes zm-next-plugin-example-tally,
# which depends on the plugin ABI this was built for.
zm_plugin_package(example_tally
    MAINTAINER "Your name <you@example.com>"
    SUMMARY    "Counts what the detector finds, for zm-next")
