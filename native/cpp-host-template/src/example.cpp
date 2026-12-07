// Example experiment: one heap node per value vs one contiguous buffer.
// Replace with your own; keep one experiment per backend name.
#include "bench.h"

#include <memory>

int main() {
  constexpr int kValues = 256;
  auto perNode = bench::measure(50, 200, 10, [](int seed) {
    std::vector<std::shared_ptr<double>> nodes;
    nodes.reserve(kValues);
    for (int i = 0; i < kValues; i++) nodes.push_back(std::make_shared<double>(i + seed));
    asm volatile("" : : "r"(nodes.data()) : "memory");
  });
  bench::printRecord("cpp-per-node-shared_ptr", "native/capture-256-numbers", perNode);

  auto packed = bench::measure(50, 200, 10, [](int seed) {
    std::vector<double> buf;
    buf.reserve(kValues);
    for (int i = 0; i < kValues; i++) buf.push_back(i + seed);
    asm volatile("" : : "r"(buf.data()) : "memory");
  });
  bench::printRecord("cpp-packed-buffer", "native/capture-256-numbers", packed);
  std::fprintf(stderr, "per-node: %.1f allocs/op, packed: %.1f allocs/op\n", perNode.allocsPerOp, packed.allocsPerOp);
}
