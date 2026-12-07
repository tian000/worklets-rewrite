cmake_minimum_required(VERSION 3.22)
project(host_jsi CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Prebuilt Hermes (macOS slice) from the device app's CocoaPods install: the
# same engine build the iOS app runs. Override for another Hermes build.
set(HERMES_DESTROOT "${CMAKE_CURRENT_SOURCE_DIR}/../device/app/ios/Pods/hermes-engine/destroot" CACHE PATH "Hermes destroot (include/ + Library/Frameworks/macosx/hermesvm.framework)")
# "reference" or a directory whose CMakeLists.txt defines a static library target `bench_core`.
set(BENCH_CORE "reference" CACHE STRING "Core implementation to link")
set(SANITIZER "" CACHE STRING "address | thread | empty")

set(HERMES_FRAMEWORK_DIR "${HERMES_DESTROOT}/Library/Frameworks/macosx")
if(NOT EXISTS "${HERMES_FRAMEWORK_DIR}/hermesvm.framework")
  message(FATAL_ERROR "hermesvm.framework not found under ${HERMES_FRAMEWORK_DIR}. Run pod install in device/app/ios first, or set HERMES_DESTROOT.")
endif()
add_library(hermesvm SHARED IMPORTED GLOBAL)
set_target_properties(hermesvm PROPERTIES
  IMPORTED_LOCATION "${HERMES_FRAMEWORK_DIR}/hermesvm.framework/Versions/Current/hermesvm"
  INTERFACE_INCLUDE_DIRECTORIES "${HERMES_DESTROOT}/include")

if(SANITIZER STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
elseif(SANITIZER STREQUAL "thread")
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

add_library(bench_core_api INTERFACE)
target_include_directories(bench_core_api INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(bench_core_api INTERFACE hermesvm)

if(BENCH_CORE STREQUAL "reference")
  add_library(bench_core STATIC reference-core/ReferenceCore.cpp)
  target_link_libraries(bench_core PUBLIC bench_core_api)
else()
  add_subdirectory("${BENCH_CORE}" core)
endif()

add_executable(host-jsi-bench src/main.cpp)
target_link_libraries(host-jsi-bench PRIVATE bench_core bench_core_api)
set_target_properties(host-jsi-bench PROPERTIES BUILD_RPATH "${HERMES_FRAMEWORK_DIR}")
