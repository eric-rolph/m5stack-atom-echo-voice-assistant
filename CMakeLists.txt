cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Build only the components that main needs
idf_build_set_property(MINIMAL_BUILD ON)
project(m5stack-atom-echo-voice-assistant)
