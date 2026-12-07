# Core for the desktop JSI host (host-jsi): configure with
#   cmake -S host-jsi -B host-jsi/build/frame-core -G Ninja -DBENCH_CORE=$PWD/candidates/frame-core/host
# Builds this candidate's portable C++ (Common/cpp) against the same JSI the
# host uses, plus the bench::Core v2 adapter.
file(GLOB_RECURSE FRAME_CORE_COMMON CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../Common/cpp/*.cpp")
add_library(bench_core STATIC "${CMAKE_CURRENT_LIST_DIR}/FrameCore.cpp" ${FRAME_CORE_COMMON})
target_include_directories(bench_core PUBLIC "${CMAKE_CURRENT_LIST_DIR}/../Common/cpp")
target_link_libraries(bench_core PUBLIC bench_core_api)
target_compile_options(
  bench_core
  PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wthread-safety
    -Wswitch-enum
    -Wshadow
    -Wimplicit-fallthrough
)
