#pragma once

#include <jsi/decorator.h>
#include <jsi/jsi.h>
#include <worklets/Core/Frame.h>
#include <worklets/StateMachines/RuntimeOwnershipMachine.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <stdexcept>

namespace worklets {

class WorkletRuntime;

inline uint64_t currentThreadToken() noexcept {
  static std::atomic<uint64_t> nextToken{1};
  thread_local uint64_t token = nextToken.fetch_add(1, std::memory_order_relaxed);
  return token;
}

/// Around-policy for facebook::jsi::WithRuntimeDecorator.
/// Fast path: if the calling thread already owns this runtime, increments
/// fastDepth_ with zero mutex traffic. Otherwise acquires exclusive ownership
/// via RuntimeOwnershipCoordinator (with wait-for-graph deadlock detection).
class OwnershipAround {
 public:
  OwnershipAround(RuntimeOwnershipCoordinator &coord, OwnershipRuntimeId ownershipId)
      : coord_(coord), ownershipId_(ownershipId) {}

  void before() {
    const uint64_t self = currentThreadToken();
    if (fastOwner_.load(std::memory_order_acquire) == self) {
      ++fastDepth_;
      return;
    }
    const AcquireStatus status = coord_.acquire(ownershipId_);
    if (status == AcquireStatus::DeadlockDetected) {
      throw std::runtime_error("[worklets] Deadlock detected: cyclic synchronous cross-runtime call");
    }
    if (status == AcquireStatus::Destroyed) {
      throw std::runtime_error("[worklets] Runtime has been destroyed");
    }
    fastDepth_ = 1;
    fastOwner_.store(self, std::memory_order_release);
  }

  void after() noexcept {
    if (--fastDepth_ > 0) {
      return;
    }
    fastOwner_.store(0, std::memory_order_release);
    coord_.release(ownershipId_);
  }

  OwnershipRuntimeId ownershipId() const noexcept { return ownershipId_; }
  RuntimeOwnershipCoordinator &coordinator() noexcept { return coord_; }

 private:
  RuntimeOwnershipCoordinator &coord_;
  OwnershipRuntimeId ownershipId_;
  std::atomic<uint64_t> fastOwner_{0};
  uint32_t fastDepth_{0};
};

/// Guarded jsi::Runtime wrapper (P2).
/// Every JSI call through this runtime enforces exclusive thread ownership.
/// No raw jsi::Runtime& ever leaves the core.
class GuardedRuntime final : public facebook::jsi::WithRuntimeDecorator<OwnershipAround> {
 public:
  GuardedRuntime(
      std::unique_ptr<facebook::jsi::Runtime> ownedRuntime,
      RuntimeOwnershipCoordinator &coord,
      OwnershipRuntimeId ownershipId)
      : facebook::jsi::WithRuntimeDecorator<OwnershipAround>(*ownedRuntime, around_),
        ownedRuntime_(std::move(ownedRuntime)),
        around_(coord, ownershipId) {}

  GuardedRuntime(
      facebook::jsi::Runtime &borrowedRuntime,
      RuntimeOwnershipCoordinator &coord,
      OwnershipRuntimeId ownershipId)
      : facebook::jsi::WithRuntimeDecorator<OwnershipAround>(borrowedRuntime, around_),
        around_(coord, ownershipId) {}

  OwnershipAround &ownershipAround() noexcept { return around_; }
  OwnershipRuntimeId ownershipId() const noexcept { return around_.ownershipId(); }

  /// Embedded per-runtime materialization cache (zero global mutex / map lookup on hot path).
  const std::shared_ptr<RuntimeMaterializationCache> &materializationCache() const noexcept {
    return materializationCache_;
  }

  /// Embedded weak back-pointer to the owning WorkletRuntime (zero RuntimePointerRegistry lock).
  void setOwnerRuntime(std::weak_ptr<WorkletRuntime> owner) noexcept {
    ownerRuntime_ = std::move(owner);
  }
  std::weak_ptr<WorkletRuntime> ownerRuntime() const noexcept { return ownerRuntime_; }

  /// Destroy the underlying runtime after clearing per-runtime JSI caches and transitioning
  /// ownership to Destroyed.
  void destroyUnderlying() {
    if (materializationCache_) {
      materializationCache_->clear();
    }
    ownerRuntime_.reset();
    around_.coordinator().destroyRuntime(around_.ownershipId());
    ownedRuntime_.reset();
  }

 private:
  std::unique_ptr<facebook::jsi::Runtime> ownedRuntime_;
  OwnershipAround around_;
  std::shared_ptr<RuntimeMaterializationCache> materializationCache_ =
      std::make_shared<RuntimeMaterializationCache>();
  std::weak_ptr<WorkletRuntime> ownerRuntime_;
};

/// Outer RAII guard to enter a GuardedRuntime once for a whole operation
/// (e.g. runSync, worker job, frame callback) so all inner JSI calls hit the
/// lock-free fast path.
class ScopedGuardedRuntimeAccess {
 public:
  explicit ScopedGuardedRuntimeAccess(GuardedRuntime &rt) : around_(rt.ownershipAround()) {
    around_.before();
  }
  ~ScopedGuardedRuntimeAccess() {
    around_.after();
  }
  ScopedGuardedRuntimeAccess(const ScopedGuardedRuntimeAccess &) = delete;
  ScopedGuardedRuntimeAccess &operator=(const ScopedGuardedRuntimeAccess &) = delete;

 private:
  OwnershipAround &around_;
};

} // namespace worklets
