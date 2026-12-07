#pragma once

#include <jsi/jsi.h>
#include <worklets/Compat/StableApi.h>
#include <worklets/Core/Frame.h>
#include <worklets/Core/GuardedRuntime.h>
#include <worklets/Core/RuntimeRegistry.h>
#include <worklets/Core/UIRunLoop.h>
#include <worklets/Core/WorkletRuntimeEngine.h>
#include <worklets/StateMachines/ReleaseQueueMachine.h>
#include <worklets/StateMachines/ShareableHostMachine.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace worklets {

/// Clear all per-runtime weak caches before destroying a runtime (prevents
/// dangling WeakObjects and Worker Runtime address-reuse collisions).
void clearPerRuntimeCaches(facebook::jsi::Runtime &rt);

/// Concrete WorkletRuntime exposed via StableApi.h forward declaration.
class WorkletRuntime {
 public:
  WorkletRuntime(
      int32_t id,
      std::string name,
      std::shared_ptr<ManagedWorkletRuntime> managed,
      std::shared_ptr<UIRunLoop> runLoop = nullptr,
      bool abortable = false)
      : id_(id),
        name_(std::move(name)),
        managed_(std::move(managed)),
        runLoop_(std::move(runLoop)),
        abortable_(abortable) {}

  ~WorkletRuntime() {
    if (runLoop_) {
      runLoop_->halt();
    }
    if (managed_ && managed_->isAlive()) {
      managed_->destroy();
    }
  }

  int32_t id() const noexcept { return id_; }
  const std::string &name() const noexcept { return name_; }
  bool abortable() const noexcept { return abortable_; }
  const std::shared_ptr<ManagedWorkletRuntime> &managed() const noexcept { return managed_; }
  const std::shared_ptr<UIRunLoop> &runLoop() const noexcept { return runLoop_; }

  GuardedRuntime &guardedRuntime() {
    return managed_->guardedRuntime();
  }

 private:
  int32_t id_;
  std::string name_;
  std::shared_ptr<ManagedWorkletRuntime> managed_;
  std::shared_ptr<UIRunLoop> runLoop_;
  bool abortable_ = false;
};

/// NativeState brand for SerializableRef objects (unforgeable from JS).
class SerializableBrand final : public facebook::jsi::NativeState {
 public:
  explicit SerializableBrand(std::shared_ptr<Serializable> s) : serializable_(std::move(s)) {}
  const std::shared_ptr<Serializable> &serializable() const noexcept { return serializable_; }

 private:
  std::shared_ptr<Serializable> serializable_;
};

/// Platform hooks supplied by iOS (RNWorkletsModule.mm) or Android (WorkletsJNI.cpp).
struct PlatformHooks {
  /// Create a fresh Hermes jsi::Runtime with ForceEagerCompilation (P4).
  std::function<std::unique_ptr<facebook::jsi::Runtime>(const std::string &name)> createHermesRuntime;
  /// Schedule a callback on the platform UI / main thread.
  std::function<void(std::function<void()>)> scheduleOnUIThread;
  /// True iff calling thread is the platform UI / main thread.
  std::function<bool()> isOnUIThread;
  /// Schedule a callback on the React Native JS thread (CallInvoker::invokeAsync).
  std::function<void(std::function<void(facebook::jsi::Runtime &)>)> scheduleOnRNThread;
  /// Optional platform VSync frame callback (CADisplayLink / Choreographer).
  std::function<void(std::function<void(double)>)> schedulePlatformFrame;
  /// Optional console log handler.
  std::function<void(const std::string &level, const std::string &msg)> consoleLog;
  /// Optional platform clock matching RN's performance.now() in ms (iOS: CACurrentMediaTime()*1000).
  std::function<double()> performanceNowMs;
  /// Optional platform timer clock matching RN timers (iOS: Date.now(), Android: performance.now()).
  std::function<double()> timerTimestampMs;
  /// Static feature flags map (from package.json / build config).
  std::unordered_map<std::string, bool> staticFeatureFlags;
};

/// Central engine for a React Native instance.
class FrameCoreEngine : public std::enable_shared_from_this<FrameCoreEngine> {
 public:
  static std::shared_ptr<FrameCoreEngine> current();
  static void setCurrent(std::shared_ptr<FrameCoreEngine> engine);

  FrameCoreEngine(facebook::jsi::Runtime &rnRuntime, PlatformHooks hooks);
  ~FrameCoreEngine();

  /// Install __frameCore and globals on RN runtime and create + initialize UI runtime.
  void install();

  /// Shutdown UI and worker runtimes cleanly (e.g. on RN reload / invalidation).
  void shutdown();

  std::shared_ptr<WorkletRuntime> uiRuntime() const;
  std::shared_ptr<UIScheduler> uiScheduler() const;
  std::shared_ptr<UIRunLoop> uiRunLoop() const;

  std::shared_ptr<WorkletRuntime> findRuntimeById(int32_t id) const;

  /// Encode any JS value into a single immutable worklets::Serializable (P6).
  std::shared_ptr<Serializable> encodeSerializable(
      facebook::jsi::Runtime &rt,
      const facebook::jsi::Value &val,
      int depth = 0,
      bool persistRemote = false);
  std::shared_ptr<Serializable> encodeSerializableImpl(
      facebook::jsi::Runtime &rt,
      const facebook::jsi::Value &val,
      int depth,
      std::vector<facebook::jsi::Object> &ancestors,
      bool persistRemote = false,
      const std::string &path = "");

  /// Wrap a Serializable into a branded JS SerializableRef object.
  facebook::jsi::Object wrapSerializableRef(facebook::jsi::Runtime &rt, std::shared_ptr<Serializable> s);

  /// Execute a Serializable worklet synchronously on target runtime with optional JSI args.
  facebook::jsi::Value runSyncWorklet(
      const std::shared_ptr<WorkletRuntime> &target,
      const std::shared_ptr<Serializable> &worklet,
      const facebook::jsi::Value *args,
      size_t argCount) FC_EXCLUDES(runtimesMu_, remoteFnMu_, customSerMu_, flagsMu_);

  /// Execute a JSI Function synchronously on target runtime with optional JSI args.
  facebook::jsi::Value runSyncFunction(
      const std::shared_ptr<WorkletRuntime> &target,
      const facebook::jsi::Function &worklet,
      const facebook::jsi::Value *args,
      size_t argCount) FC_EXCLUDES(runtimesMu_, remoteFnMu_, customSerMu_, flagsMu_);

  /// Install Reanimated's frame source into the UI run loop.
  void installRequestAnimationFrame(
      facebook::jsi::Runtime &uiRt,
      const RequestAnimationFrameHostFunction &rafFn) FC_EXCLUDES(runtimesMu_, remoteFnMu_, customSerMu_, flagsMu_);

  /// Forward a JSError thrown on UI/Worker runtime to RN's ErrorUtils.reportFatalError.
  void reportErrorToRN(facebook::jsi::Runtime &rt, const facebook::jsi::JSError &e)
      FC_EXCLUDES(runtimesMu_, remoteFnMu_, customSerMu_, flagsMu_);

  /// Install __frameCore proxy on any runtime (RN, UI, or Worker).
  void installProxyOnRuntime(facebook::jsi::Runtime &rt, int32_t runtimeKind, int32_t runtimeId)
      FC_EXCLUDES(runtimesMu_, remoteFnMu_, customSerMu_, flagsMu_);

  /// Remote function helpers (used by RemoteFunctions.cpp & FrameCodec.cpp).
  uint64_t registerRemoteFunction(facebook::jsi::Runtime &rt, facebook::jsi::Function fn)
      FC_EXCLUDES(remoteFnMu_);
  std::shared_ptr<facebook::jsi::Function> lookupRemoteFunction(uint64_t handleId)
      FC_EXCLUDES(remoteFnMu_);
  size_t remoteFunctionCount() const FC_EXCLUDES(remoteFnMu_);
  void scheduleReleaseRemoteFunction(uint64_t handleId);
  void drainRemoteFunctionReleases(facebook::jsi::Runtime &rnRt) FC_EXCLUDES(remoteFnMu_);
  void invokeRemoteFunctionOnRN(
      uint64_t handleId,
      std::shared_ptr<Serializable> argsSerializable,
      std::string callerStack = {}) FC_EXCLUDES(remoteFnMu_);

 private:
  struct RemoteFunctionEntry {
    uint64_t id = 0;
    std::shared_ptr<facebook::jsi::Function> fn;
  };

  facebook::jsi::Runtime &rnRuntime_;
  PlatformHooks hooks_;
  RuntimeOwnershipCoordinator coord_;
  std::atomic<bool> rnAlive_{true};

  std::shared_ptr<UIScheduler> uiScheduler_;
  std::shared_ptr<UIRunLoop> uiRunLoop_;
  std::shared_ptr<WorkletRuntime> uiRuntime_;

  mutable Mutex runtimesMu_;
  int32_t nextRuntimeId_ FC_GUARDED_BY(runtimesMu_) = 4; // 1=RN, 2=UI, 3=reserved for Worker kind
  /// P3: weak_ptr so Worker WorkletRuntimes are collected when JS drops all references to them.
  std::unordered_map<int32_t, std::weak_ptr<WorkletRuntime>> workerRuntimes_ FC_GUARDED_BY(runtimesMu_);
  std::unordered_map<int32_t, std::string> abortedRuntimeNames_ FC_GUARDED_BY(runtimesMu_);

  mutable Mutex remoteFnMu_;
  uint64_t nextRemoteFnId_ FC_GUARDED_BY(remoteFnMu_) = 1;
  std::unordered_map<uint64_t, std::shared_ptr<facebook::jsi::Function>> remoteFunctions_ FC_GUARDED_BY(remoteFnMu_);
  ReleaseQueueMachine<uint64_t> remoteFnReleaseQueue_;

  struct CustomSerializableEntry {
    int32_t typeId = 0;
    std::shared_ptr<Serializable> determine;
    std::shared_ptr<Serializable> pack;
    std::shared_ptr<Serializable> unpack;
  };
  mutable Mutex customSerMu_;
  std::vector<CustomSerializableEntry> customSerializables_ FC_GUARDED_BY(customSerMu_);
  std::thread::id rnThreadId_{};

  mutable Mutex flagsMu_;
  std::unordered_map<std::string, bool> dynamicFlags_ FC_GUARDED_BY(flagsMu_);
};

} // namespace worklets
