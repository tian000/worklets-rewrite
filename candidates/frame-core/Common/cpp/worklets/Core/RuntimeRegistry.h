#pragma once

#include <jsi/jsi.h>
#include <worklets/Compat/StableApi.h>
#include <worklets/Core/GuardedRuntime.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace worklets {

/// Platform UI-thread scheduler (iOS main queue, Android main Looper).
class UIScheduler {
 public:
  using ScheduleFn = std::function<void(std::function<void()>)>;
  using IsOnUIFn = std::function<bool()>;

  UIScheduler(ScheduleFn scheduleFn, IsOnUIFn isOnUIFn)
      : scheduleFn_(std::move(scheduleFn)), isOnUIFn_(std::move(isOnUIFn)) {}

  void scheduleOnUI(std::function<void()> job) {
    if (scheduleFn_) {
      scheduleFn_(std::move(job));
    }
  }

  bool isOnUIThread() const {
    return isOnUIFn_ ? isOnUIFn_() : false;
  }

 private:
  ScheduleFn scheduleFn_;
  IsOnUIFn isOnUIFn_;
};

/// NativeState brand for UIRuntimeHolder (unforgeable from JS).
class WorkletRuntimeHolderBrand final : public facebook::jsi::NativeState {
 public:
  explicit WorkletRuntimeHolderBrand(std::shared_ptr<WorkletRuntime> rt) : rt_(std::move(rt)) {}
  const std::shared_ptr<WorkletRuntime> &runtime() const noexcept { return rt_; }

 private:
  std::shared_ptr<WorkletRuntime> rt_;
};

/// NativeState brand for UISchedulerHolder (unforgeable from JS).
class UISchedulerHolderBrand final : public facebook::jsi::NativeState {
 public:
  explicit UISchedulerHolderBrand(std::shared_ptr<UIScheduler> sched) : sched_(std::move(sched)) {}
  const std::shared_ptr<UIScheduler> &scheduler() const noexcept { return sched_; }

 private:
  std::shared_ptr<UIScheduler> sched_;
};

/// Global registry mapping guarded jsi::Runtime* -> weak_ptr<WorkletRuntime>
/// so StableApi's getWeakRuntimeFromJSIRuntime(rt) works in O(1).
class RuntimePointerRegistry {
 public:
  static RuntimePointerRegistry &shared() {
    static RuntimePointerRegistry instance;
    return instance;
  }

  void registerRuntime(facebook::jsi::Runtime *ptr, std::weak_ptr<WorkletRuntime> weak) {
    if (auto *grt = dynamic_cast<GuardedRuntime *>(ptr)) {
      grt->setOwnerRuntime(weak);
    }
    MutexLock lock(mu_);
    map_[ptr] = std::move(weak);
  }

  void unregisterRuntime(facebook::jsi::Runtime *ptr) {
    if (auto *grt = dynamic_cast<GuardedRuntime *>(ptr)) {
      grt->setOwnerRuntime({});
    }
    MutexLock lock(mu_);
    map_.erase(ptr);
  }

  std::weak_ptr<WorkletRuntime> find(facebook::jsi::Runtime *ptr) const {
    // Lock-free O(1) fast path: GuardedRuntime owns its weak WorkletRuntime back-pointer directly.
    if (auto *grt = dynamic_cast<GuardedRuntime *>(ptr)) {
      return grt->ownerRuntime();
    }
    MutexLock lock(mu_);
    auto it = map_.find(ptr);
    if (it == map_.end()) return {};
    return it->second;
  }

 private:
  mutable Mutex mu_;
  std::unordered_map<facebook::jsi::Runtime *, std::weak_ptr<WorkletRuntime>> map_ FC_GUARDED_BY(mu_);
};

} // namespace worklets
