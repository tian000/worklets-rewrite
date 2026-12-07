# Core for the desktop JSI host (host-jsi): configure with
#   cmake -S host-jsi -B host-jsi/build/cpp-skeleton -G Ninja -DBENCH_CORE=$PWD/candidates/cpp-skeleton/host
# Builds this candidate's portable C++ (Common/cpp) against the same JSI the
# host uses, plus the bench::Core adapter.
file(GLOB_RECURSE SKELETON_COMMON CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../Common/cpp/*.cpp")
add_library(bench_core STATIC "${CMAKE_CURRENT_LIST_DIR}/SkeletonCore.cpp" ${SKELETON_COMMON})
target_include_directories(bench_core PUBLIC "${CMAKE_CURRENT_LIST_DIR}/../Common/cpp")
target_link_libraries(bench_core PUBLIC bench_core_api)
