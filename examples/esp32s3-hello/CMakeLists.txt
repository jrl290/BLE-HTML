cmake_minimum_required(VERSION 3.16)
list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../../device/esp-idf)   # PlatformIO puts src/ in this list too
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(blehtml_hello)
