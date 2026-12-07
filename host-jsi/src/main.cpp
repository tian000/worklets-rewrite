// Desktop JSI host: runs a JS driver against a candidate core on real Hermes
// runtimes and threads, so C++ cores can be iterated on (and run under ASan /
// TSan) without a simulator.
//
//   host-jsi-bench --bundle <driver.js> [--args '<json>'] [--timeout-s 600]
//                  [--detect-concurrency] [--default-compile lazy|eager|smart]
//
// stdout: one JSON object per line from the driver (`__emit`), then a final
// {"type":"stats",...} line with the core's counters. Exit code 0 on success.
//
// --detect-concurrency wraps every runtime the host creates (and the main
// runtime) so that two threads inside the same runtime at once are counted and
// the first occurrence is reported with a backtrace. The regression gates
// (docs/GATES.md) turn it on; plain benchmark runs leave it off.
#include <bench/Core.h>
#include <hermes/hermes.h>
#include <jsi/decorator.h>
#include <jsi/instrumentation.h>
#include <jsi/jsi.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <execinfo.h>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <malloc/malloc.h>
#endif

namespace jsi = facebook::jsi;

namespace {

// --- options ---------------------------------------------------------------------

bool gDetectConcurrency = false;
bench::CompileMode gPlatformDefault = bench::CompileMode::Lazy;

// --- concurrency detector ------------------------------------------------------------

struct DetectorState {
  std::string name;
  std::atomic<std::thread::id> owner{};
};

std::atomic<long> gViolations{0};
std::mutex gFirstViolationMutex;
std::string gFirstViolation;

thread_local std::unordered_map<const DetectorState *, int> tlsDepth;

std::string threadName() {
  char name[64] = {0};
#if defined(__APPLE__)
  pthread_getname_np(pthread_self(), name, sizeof(name));
#endif
  std::ostringstream ss;
  ss << (name[0] ? name : "unnamed") << " (" << std::this_thread::get_id() << ")";
  return ss.str();
}

void recordViolation(const DetectorState &state) {
  if (gViolations.fetch_add(1) != 0) return;
  void *frames[48];
  int n = backtrace(frames, 48);
  char **symbols = backtrace_symbols(frames, n);
  std::ostringstream ss;
  ss << "runtime '" << state.name << "' entered by " << threadName() << " while another thread was inside it\n";
  for (int i = 0; i < n && symbols; i++) ss << "    " << symbols[i] << "\n";
  free(symbols);
  std::lock_guard<std::mutex> lock(gFirstViolationMutex);
  gFirstViolation = ss.str();
  std::cerr << "[host] CONCURRENCY VIOLATION: " << gFirstViolation << std::flush;
}

struct DetectWith {
  DetectorState *state;
  void before() {
    int &depth = tlsDepth[state];
    if (depth++ == 0) {
      std::thread::id none{};
      if (!state->owner.compare_exchange_strong(none, std::this_thread::get_id())) recordViolation(*state);
    }
  }
  void after() {
    int &depth = tlsDepth[state];
    if (--depth == 0) {
      auto me = std::this_thread::get_id();
      state->owner.compare_exchange_strong(me, std::thread::id{});
    }
  }
};

/// Owns the plain runtime and forwards every JSI call through DetectWith.
class DetectingRuntime : public jsi::WithRuntimeDecorator<DetectWith> {
 public:
  DetectingRuntime(std::unique_ptr<jsi::Runtime> plain, std::unique_ptr<DetectorState> state)
      : jsi::WithRuntimeDecorator<DetectWith>(*plain, with_), plain_(std::move(plain)), state_(std::move(state)), with_{state_.get()} {}

 private:
  std::unique_ptr<jsi::Runtime> plain_;
  std::unique_ptr<DetectorState> state_;
  DetectWith with_;
};

// --- runtimes ----------------------------------------------------------------------------

std::atomic<int> gRuntimeCount{0};

std::unique_ptr<jsi::Runtime> makeRuntime(const bench::RuntimeOptions &options) {
  auto mode = options.compile == bench::CompileMode::PlatformDefault ? gPlatformDefault : options.compile;
  auto builder = ::hermes::vm::RuntimeConfig::Builder().withMicrotaskQueue(true).withEnableHermesInternal(true);
  if (mode == bench::CompileMode::Lazy) builder.withCompilationMode(::hermes::vm::ForceLazyCompilation);
  if (mode == bench::CompileMode::Eager) builder.withCompilationMode(::hermes::vm::ForceEagerCompilation);
  std::unique_ptr<jsi::Runtime> rt = facebook::hermes::makeHermesRuntime(builder.build());
  // Every runtime gets `gc()` so drivers can collect before reading memory.
  rt->global().setProperty(*rt, "gc", jsi::Function::createFromHostFunction(*rt, jsi::PropNameID::forAscii(*rt, "gc"), 0,
      [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) {
        r.instrumentation().collectGarbage("host-jsi gc()");
        return jsi::Value::undefined();
      }));
  gRuntimeCount++;
  if (!gDetectConcurrency) return rt;
  auto state = std::make_unique<DetectorState>();
  state->name = options.name.empty() ? "runtime-" + std::to_string(gRuntimeCount.load()) : options.name;
  return std::make_unique<DetectingRuntime>(std::move(rt), std::move(state));
}

// --- main loop ------------------------------------------------------------------------------

class MainLoop {
 public:
  void post(std::function<void(jsi::Runtime &)> task) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tasks_.push_back(std::move(task));
    }
    cv_.notify_one();
  }

  /// Run tasks until `done()` or the deadline. Returns false on timeout.
  bool run(jsi::Runtime &rt, const std::function<bool()> &done, std::chrono::steady_clock::time_point deadline) {
    rt.drainMicrotasks();
    while (!done()) {
      std::function<void(jsi::Runtime &)> task;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!cv_.wait_until(lock, deadline, [&] { return !tasks_.empty(); })) {
          return false;
        }
        task = std::move(tasks_.front());
        tasks_.pop_front();
      }
      task(rt);
      rt.drainMicrotasks();
    }
    return true;
  }

  /// Drop tasks still queued (they may hold JS values of the main runtime).
  void clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    tasks_.clear();
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::function<void(jsi::Runtime &)>> tasks_;
};

// --- memory -------------------------------------------------------------------------------------

std::pair<double, double> memoryKb() {
#if defined(__APPLE__)
  task_vm_info_data_t info;
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  double footprint = task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS
      ? static_cast<double>(info.phys_footprint) / 1024
      : -1;
  malloc_statistics_t stats;
  malloc_zone_statistics(nullptr, &stats);
  return {footprint, static_cast<double>(stats.size_in_use) / 1024};
#else
  return {-1, -1};
#endif
}

// --- native-access stress (what Reanimated does with the UI runtime) ------------------------------

struct StressRun {
  int runtimeId = 0;
  std::chrono::steady_clock::time_point deadline;
  long calls = 0;
  long bursts = 0;
  std::string error;
};

class NativeStress {
 public:
  NativeStress(bench::Core &core, MainLoop &loop) : core_(core), loop_(loop) {}

  /// Start a stress run; `onDone` (a main-runtime function) is called on the main thread with the result.
  bool start(jsi::Runtime &main, int runtimeId, double ms, jsi::Function onDone) {
    int token = nextToken_++;
    callbacks_.emplace(token, std::make_shared<jsi::Function>(std::move(onDone)));
    auto run = std::make_shared<StressRun>();
    run->runtimeId = runtimeId;
    run->deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(static_cast<long>(ms * 1000));
    if (!schedule(run, token)) {
      callbacks_.erase(token);
      return false;
    }
    return true;
  }

  void clear() {
    callbacks_.clear();
  }

 private:
  bool schedule(const std::shared_ptr<StressRun> &run, int token) {
    return core_.runNative(run->runtimeId, [this, run, token](jsi::Runtime &rt) { burst(rt, run, token); });
  }

  void burst(jsi::Runtime &rt, const std::shared_ptr<StressRun> &run, int token) {
    static const std::string kEvent = R"({"type":"scroll","contentOffset":{"x":0,"y":123.5},"layoutMeasurement":{"width":390,"height":844},"target":42})";
    try {
      // The calls Reanimated makes when it delivers a native event: parse the payload, build objects,
      // touch globals, from the native (UI) thread, without going through the core.
      for (int i = 0; i < 64; i++) {
        auto event = jsi::Value::createFromJsonUtf8(rt, reinterpret_cast<const uint8_t *>(kEvent.data()), kEvent.size());
        jsi::Object wrapper(rt);
        wrapper.setProperty(rt, "eventName", jsi::String::createFromAscii(rt, "onScroll"));
        wrapper.setProperty(rt, "payload", event);
        wrapper.setProperty(rt, "seq", static_cast<double>(run->calls));
        rt.global().setProperty(rt, "__nativeLastEvent", wrapper);
        run->calls += rt.global().getProperty(rt, "__nativeLastEvent").isObject() ? 1 : 0;
      }
    } catch (const std::exception &e) {
      run->error = e.what();
    }
    run->bursts++;
    if (run->error.empty() && std::chrono::steady_clock::now() < run->deadline && schedule(run, token)) return;
    loop_.post([this, run, token](jsi::Runtime &main) {
      auto it = callbacks_.find(token);
      if (it == callbacks_.end()) return;
      auto fn = it->second;
      callbacks_.erase(it);
      jsi::Object result(main);
      result.setProperty(main, "calls", static_cast<double>(run->calls));
      result.setProperty(main, "bursts", static_cast<double>(run->bursts));
      result.setProperty(main, "error", jsi::String::createFromUtf8(main, run->error));
      fn->call(main, result);
    });
  }

  bench::Core &core_;
  MainLoop &loop_;
  int nextToken_ = 1;
  std::unordered_map<int, std::shared_ptr<jsi::Function>> callbacks_;
};

// --- host globals -----------------------------------------------------------------------------------

void installHostGlobals(jsi::Runtime &rt, bool &done, int &exitCode, NativeStress &stress) {
  auto global = rt.global();
  auto fn = [&rt](const char *name, unsigned argc, jsi::HostFunctionType body) {
    return jsi::Function::createFromHostFunction(rt, jsi::PropNameID::forAscii(rt, name), argc, std::move(body));
  };
  static const auto start = std::chrono::steady_clock::now();
  auto performance = jsi::Object(rt);
  performance.setProperty(rt, "now", fn("now", 0, [](jsi::Runtime &, const jsi::Value &, const jsi::Value *, size_t) {
    return jsi::Value(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
  }));
  global.setProperty(rt, "performance", performance);
  global.setProperty(rt, "gc", fn("gc", 0, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) {
    r.instrumentation().collectGarbage("host-jsi gc()");
    return jsi::Value::undefined();
  }));
  global.setProperty(rt, "__emit", fn("__emit", 1, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t) {
    std::cout << args[0].asString(r).utf8(r) << "\n" << std::flush;
    return jsi::Value::undefined();
  }));
  global.setProperty(rt, "__log", fn("__log", 1, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t) {
    std::cerr << "[js] " << args[0].toString(r).utf8(r) << "\n";
    return jsi::Value::undefined();
  }));
  global.setProperty(rt, "__done", fn("__done", 1, [&done, &exitCode](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) {
    exitCode = count > 0 && args[0].isNumber() ? static_cast<int>(args[0].asNumber()) : 0;
    done = true;
    return jsi::Value::undefined();
  }));

  // Harness-side measurement for the regression gates; nothing here asks the core anything.
  auto host = jsi::Object(rt);
  host.setProperty(rt, "memory", fn("memory", 0, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) {
    auto [footprint, malloced] = memoryKb();
    jsi::Object out(r);
    out.setProperty(r, "footprintKb", footprint);
    out.setProperty(r, "mallocInUseKb", malloced);
    return out;
  }));
  host.setProperty(rt, "concurrency", fn("concurrency", 0, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) {
    jsi::Object out(r);
    out.setProperty(r, "enabled", gDetectConcurrency);
    out.setProperty(r, "violations", static_cast<double>(gViolations.load()));
    std::lock_guard<std::mutex> lock(gFirstViolationMutex);
    out.setProperty(r, "first", jsi::String::createFromUtf8(r, gFirstViolation));
    return out;
  }));
  host.setProperty(rt, "nativeStress", fn("nativeStress", 3, [&stress](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t n) {
    if (n < 3 || !args[0].isNumber() || !args[1].isNumber()) throw jsi::JSError(r, "nativeStress(runtimeId, ms, onDone)");
    return jsi::Value(stress.start(r, static_cast<int>(args[0].asNumber()), args[1].asNumber(), args[2].asObject(r).asFunction(r)));
  }));
  global.setProperty(rt, "__host", host);
}

std::string readFile(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + path);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

} // namespace

int main(int argc, char **argv) {
  std::string bundlePath;
  std::string argsJson = "{}";
  int timeoutS = 600;
  for (int i = 1; i < argc; i++) {
    std::string flag = argv[i];
    if (flag == "--detect-concurrency") {
      gDetectConcurrency = true;
      continue;
    }
    if (i + 1 >= argc) break;
    if (flag == "--bundle") bundlePath = argv[++i];
    else if (flag == "--args") argsJson = argv[++i];
    else if (flag == "--timeout-s") timeoutS = std::stoi(argv[++i]);
    else if (flag == "--default-compile") {
      std::string mode = argv[++i];
      gPlatformDefault = mode == "eager" ? bench::CompileMode::Eager : mode == "smart" ? bench::CompileMode::PlatformDefault : bench::CompileMode::Lazy;
    }
  }
  if (bundlePath.empty()) {
    std::cerr << "usage: host-jsi-bench --bundle <driver.js> [--args '<json>'] [--timeout-s N] [--detect-concurrency] [--default-compile lazy|eager|smart]\n";
    return 2;
  }

  MainLoop loop;
  auto core = bench::createCore();
  NativeStress stress(*core, loop);
  bool done = false;
  int exitCode = 1;
  bool ok = false;
  {
    auto main = makeRuntime({"main", bench::CompileMode::PlatformDefault});
    try {
      installHostGlobals(*main, done, exitCode, stress);
      main->global().setProperty(*main, "__args", jsi::String::createFromUtf8(*main, argsJson));
      main->global().setProperty(*main, "__coreName", jsi::String::createFromUtf8(*main, core->name()));
      bench::HostServices services{
          [&loop](std::function<void(jsi::Runtime &)> task) { loop.post(std::move(task)); },
          [] { return makeRuntime({}); },
          [](const bench::RuntimeOptions &options) { return makeRuntime(options); }};
      core->install(*main, services);
      main->evaluateJavaScript(std::make_shared<jsi::StringBuffer>(readFile(bundlePath)), bundlePath);
      ok = loop.run(*main, [&] { return done; }, std::chrono::steady_clock::now() + std::chrono::seconds(timeoutS));
      if (!ok) std::cerr << "[host] timed out after " << timeoutS << " s\n";
    } catch (const jsi::JSError &e) {
      std::cerr << "[host] uncaught JS error: " << e.getMessage() << "\n" << e.getStack() << "\n";
    } catch (const std::exception &e) {
      std::cerr << "[host] error: " << e.what() << "\n";
    }
    std::cout << "{\"type\":\"stats\",\"core\":\"" << core->name() << "\",\"concurrencyViolations\":" << gViolations.load();
    for (const auto &[k, v] : core->stats()) std::cout << ",\"" << k << "\":" << v;
    std::cout << "}\n" << std::flush;
    core->shutdown();
    stress.clear();
    loop.clear();
  }
  return ok && done ? exitCode : 1;
}
