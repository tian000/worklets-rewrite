// Interface between the desktop JSI host (host-jsi) and a candidate's C++ core.
//
// The host owns the "React Native" main runtime and its thread/run loop. A
// core installs `globalThis.__core` into that runtime and manages its own
// worker runtimes and threads. The JS-visible API mirrors the Node contract
// (src/contract/backend.ts):
//
//   __core.createRuntime(name)                 -> runtime id (number)
//   __core.destroyRuntime(id)
//   __core.runSync(id, code, captures, ...args) -> result (blocks the main thread)
//   __core.runAsync(id, code, captures, ...args)-> Promise<result>
//   __core.makeSharedNumber(initial)           -> { get(), set(v) } usable inside worklets via captures
//   __core.stats()                             -> { liveHandles, ...counters }
//
// `code` is a function expression `(function (captures, ...args) { ... })`.
// Calls on one runtime run in FIFO order; errors keep name and message.
//
// Contract v2 (used by the regression gates, docs/GATES.md):
//
//   __core.uiRuntime()                        -> id of the core's UI runtime (the one native code and
//                                                frame callbacks use; created on first call, never destroyed)
//   __core.makeWorklet(code, captures)        -> a worklet value: may be passed as an argument or placed
//                                                inside captures (also inside other worklets' captures). On
//                                                the target runtime it is a function `(...args) =>
//                                                code(captures, ...args)`. Like a Babel-plugin worklet, the
//                                                same worklet value may be sent many times and captured by
//                                                many other worklets.
//   Core::runNative(id, fn)                    -> run `fn` on the thread where native libraries use that
//                                                runtime (for the UI runtime: the UI thread), with the
//                                                runtime as native code gets it (StableApi's
//                                                getJSIRuntimeFromWorkletRuntime). Native code then calls
//                                                JSI directly, without asking the core, the way Reanimated
//                                                delivers events.
//
// Runtimes must be created with HostServices::makeRuntime / makeRuntimeWith: the host wraps them to
// detect two threads inside one runtime and reads their memory. A core states the Hermes options it
// needs in RuntimeOptions instead of building runtimes itself.
#pragma once

#include <jsi/jsi.h>

#include <functional>
#include <map>
#include <memory>
#include <string>

namespace bench {

/// How the host compiles source evaluated in a runtime. `PlatformDefault` behaves like the
/// Android Hermes build production apps ship (functions compiled lazily, keeping the compiler state of
/// every compiled module alive until its code is collected).
enum class CompileMode { PlatformDefault, Eager, Lazy };

struct RuntimeOptions {
  std::string name;
  CompileMode compile = CompileMode::PlatformDefault;
};

struct HostServices {
  /// Run `task` on the main thread's loop (thread-safe). Microtasks are drained after each task.
  std::function<void(std::function<void(facebook::jsi::Runtime &)>)> postToMain;
  /// Create a fresh JS runtime with the platform-default options.
  std::function<std::unique_ptr<facebook::jsi::Runtime>()> makeRuntime;
  /// Create a fresh JS runtime with explicit options (contract v2).
  std::function<std::unique_ptr<facebook::jsi::Runtime>(const RuntimeOptions &)> makeRuntimeWith;
};

class Core {
 public:
  virtual ~Core() = default;
  /// Short name used in result records (e.g. "reference-jsi", "cpp-skeleton").
  virtual std::string name() const = 0;
  /// Install `globalThis.__core` into the main runtime. Called once, on the main thread.
  virtual void install(facebook::jsi::Runtime &main, const HostServices &host) = 0;
  /// Counters reported with results (must include "liveHandles").
  virtual std::map<std::string, double> stats() = 0;
  /// Stop worker threads and destroy worker runtimes. Called on the main thread before exit.
  virtual void shutdown() = 0;
  /// Contract v2: run `fn` where native code uses runtime `id` (see above). Returns false if the
  /// core does not implement it or the runtime is unknown; `fn` is then not called.
  virtual bool runNative(int /*id*/, std::function<void(facebook::jsi::Runtime &)> /*fn*/) {
    return false;
  }
};

/// Implemented by exactly one linked core library.
std::unique_ptr<Core> createCore();

} // namespace bench
