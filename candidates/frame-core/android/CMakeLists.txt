cmake_minimum_required(VERSION 3.13)
project(worklets)

set(CMAKE_CXX_STANDARD 20)
set(COMMON_CPP "${CMAKE_CURRENT_SOURCE_DIR}/../Common/cpp")
set(ANDROID_CPP "${CMAKE_CURRENT_SOURCE_DIR}/src/main/cpp")

find_package(ReactAndroid REQUIRED CONFIG)
find_package(fbjni REQUIRED CONFIG)
find_package(hermes-engine REQUIRED CONFIG)

if(TARGET hermes-engine::hermesvm)
  set(HERMES_TARGET hermes-engine::hermesvm)
elseif(TARGET hermes-engine::libhermes)
  set(HERMES_TARGET hermes-engine::libhermes)
else()
  message(FATAL_ERROR "No Hermes target found (expected hermes-engine::hermesvm or hermes-engine::libhermes)")
endif()

file(GLOB_RECURSE WORKLETS_SOURCES CONFIGURE_DEPENDS "${COMMON_CPP}/*.cpp" "${ANDROID_CPP}/*.cpp")
add_library(worklets SHARED ${WORKLETS_SOURCES})
target_include_directories(worklets PUBLIC "${COMMON_CPP}")
target_compile_options(
  worklets
  PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wthread-safety
    -Wswitch-enum
    -Wshadow
    -Wimplicit-fallthrough
)
target_link_libraries(
  worklets
  ReactAndroid::jsi
  ReactAndroid::reactnative
  ReactAndroid::hermestooling
  ${HERMES_TARGET}
  fbjni::fbjni
  log
)
