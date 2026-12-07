cmake_minimum_required(VERSION 3.13)
project(worklets)

set(CMAKE_CXX_STANDARD 20)
set(COMMON_CPP "${CMAKE_CURRENT_SOURCE_DIR}/../Common/cpp")

find_package(ReactAndroid REQUIRED CONFIG)

file(GLOB_RECURSE WORKLETS_SOURCES CONFIGURE_DEPENDS "${COMMON_CPP}/*.cpp")
add_library(worklets SHARED ${WORKLETS_SOURCES})
target_include_directories(worklets PUBLIC "${COMMON_CPP}")
target_link_libraries(worklets ReactAndroid::jsi)
