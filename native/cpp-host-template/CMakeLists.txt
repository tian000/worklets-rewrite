# Template for host-side native experiments in C++ (no JS engine): value
# representations, handle tables, queues. Counts allocations and writes the
# shared JSONL schema so `npm run compare` works on the output.
#   cmake -S native/cpp-host-template -B native/cpp-host-template/build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build native/cpp-host-template/build && native/cpp-host-template/build/example >> results/native-cpp.jsonl
cmake_minimum_required(VERSION 3.22)
project(cpp_host_template CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_executable(example src/example.cpp)
