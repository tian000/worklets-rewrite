// Counting allocator + timing + JSONL record writer for native experiments.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <new>
#include <string>
#include <vector>

namespace bench {

inline std::atomic<unsigned long long> allocs{0};
inline std::atomic<unsigned long long> bytes{0};

struct Measurement {
  std::vector<double> samplesMs;
  int opsPerSample;
  double allocsPerOp;
  double bytesPerOp;
};

/// Time `samples` batches of `ops` calls after `warmup` batches, counting allocations.
inline Measurement measure(int warmup, int samples, int ops, const std::function<void(int)> &f) {
  for (int s = 0; s < warmup; s++)
    for (int i = 0; i < ops; i++) f(s * ops + i);
  std::vector<double> out;
  out.reserve(samples);
  auto a0 = allocs.load(), b0 = bytes.load();
  for (int s = 0; s < samples; s++) {
    auto t = std::chrono::steady_clock::now();
    for (int i = 0; i < ops; i++) f((warmup + s) * ops + i);
    out.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
  }
  double total = double(samples) * ops;
  return {std::move(out), ops, double(allocs.load() - a0) / total, double(bytes.load() - b0) / total};
}

/// One line of docs/RESULT-SCHEMA.md (latency fields; `compare` recomputes distributions).
inline void printRecord(const std::string &backend, const std::string &workload, const Measurement &m) {
  std::string raw;
  for (size_t i = 0; i < m.samplesMs.size(); i++) raw += (i ? "," : "") + std::to_string(m.samplesMs[i]);
#ifdef NDEBUG
  const char *config = "release";
#else
  const char *config = "debug";
#endif
  std::printf(
      "{\"type\":\"worklets-rewrite-bench\",\"schemaVersion\":1,\"runId\":\"native-cpp\",\"timestamp\":\"\","
      "\"backend\":{\"name\":\"%s\",\"version\":\"0\"},"
      "\"environment\":{\"engine\":\"cpp-native\",\"engineVersion\":\"\",\"platform\":\"darwin\",\"arch\":\"arm64\",\"cpu\":\"\",\"target\":\"host\",\"buildConfiguration\":\"%s\"},"
      "\"workload\":{\"id\":\"%s\",\"kind\":\"latency\",\"description\":\"native host experiment\"},"
      "\"method\":{\"warmupSamples\":0,\"samples\":%zu,\"opsPerSample\":%d,\"timer\":\"steady_clock\"},"
      "\"msPerOp\":null,\"rawSampleMs\":[%s],\"metrics\":{\"allocsPerOp\":%f,\"bytesPerOp\":%f},\"notes\":[]}\n",
      backend.c_str(), config, workload.c_str(), m.samplesMs.size(), m.opsPerSample, raw.c_str(), m.allocsPerOp, m.bytesPerOp);
}

} // namespace bench

// Global operator new/delete overrides that count allocation requests and bytes.
// Include this header in exactly one translation unit.
void *operator new(std::size_t n) {
  bench::allocs.fetch_add(1, std::memory_order_relaxed);
  bench::bytes.fetch_add(n, std::memory_order_relaxed);
  if (void *p = std::malloc(n ? n : 1)) return p;
  throw std::bad_alloc();
}
void operator delete(void *p) noexcept {
  std::free(p);
}
void operator delete(void *p, std::size_t) noexcept {
  std::free(p);
}
