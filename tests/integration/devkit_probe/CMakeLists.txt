# A second out-of-tree plugin, for tests/integration/devkit_template.py: it
# gives the template plugin something to count and says what came back.
# No schema, so the version is given here.
cmake_minimum_required(VERSION 3.19)
project(devkit_probe LANGUAGES CXX)
find_package(zm-next 0.2 REQUIRED)
zm_plugin(devkit_probe SOURCES devkit_probe.cpp VERSION 0.1.0 VENDOR "zm-next tests" ZM_NEXT_MIN 0.2.0)
