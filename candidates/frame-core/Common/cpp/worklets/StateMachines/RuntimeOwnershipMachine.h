#pragma once

#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>

namespace worklets {

/// Mirrors specs/runtime-ownership/Ownership.tla (P2 & P8).
/// Exclusive ownership per runtime with nested reentry and wait-for-graph
/// deadlock detection. The coordinator mutex is ONLY held during state
/// transitions, NEVER while executing JSI.
enum class OwnershipState : uint8_t {
  Idle,
  Owned,
  Destroyed,
};

enum class AcquireStatus : uint8_t {
  Acquired,
  DeadlockDetected,
  Destroyed,
};

using OwnershipRuntimeId = uint64_t;

class RuntimeOwnershipCoordinator {
 public:
  static RuntimeOwnershipCoordinator &shared() {
    static RuntimeOwnershipCoordinator instance;
    return instance;
  }

  static constexpr bool isLegalTransition(OwnershipState from, OwnershipState to) noexcept {
    if (from == to) return true;
    switch (from) {
      case OwnershipState::Idle:
        return to == OwnershipState::Owned || to == OwnershipState::Destroyed;
      case OwnershipState::Owned:
        return to == OwnershipState::Idle;
      case OwnershipState::Destroyed:
        return false;
    }
    return false;
  }

  OwnershipRuntimeId registerRuntime() {
    std::lock_guard<std::mutex> lock(mu_);
    OwnershipRuntimeId id = nextId_++;
    runtimes_.emplace(id, RuntimeSlot{});
    return id;
  }

  /// Acquire exclusive ownership of rtId for the calling thread (reentrant).
  /// Blocks if another thread owns rtId without forming a cycle; fails fast
  /// with DeadlockDetected if waiting would form a cycle in the wait-for graph.
  AcquireStatus acquire(OwnershipRuntimeId rtId, std::thread::id tid = std::this_thread::get_id()) {
    std::unique_lock<std::mutex> lock(mu_);
    auto it = runtimes_.find(rtId);
    if (it == runtimes_.end() || it->second.state == OwnershipState::Destroyed) {
      return AcquireStatus::Destroyed;
    }

    auto &slot = it->second;
    if (slot.state == OwnershipState::Idle) {
      setStateLocked(slot, OwnershipState::Owned);
      slot.owner = tid;
      slot.depth = 1;
      return AcquireStatus::Acquired;
    }

    if (slot.owner == tid) {
      slot.depth += 1;
      return AcquireStatus::Acquired;
    }

    if (wouldDeadlockLocked(tid, rtId)) {
      return AcquireStatus::DeadlockDetected;
    }

    waitingOn_[tid] = rtId;
    cv_.wait(lock, [&]() {
      auto cur = runtimes_.find(rtId);
      return cur == runtimes_.end() || cur->second.state != OwnershipState::Owned;
    });
    waitingOn_.erase(tid);

    auto after = runtimes_.find(rtId);
    if (after == runtimes_.end() || after->second.state == OwnershipState::Destroyed) {
      return AcquireStatus::Destroyed;
    }
    setStateLocked(after->second, OwnershipState::Owned);
    after->second.owner = tid;
    after->second.depth = 1;
    return AcquireStatus::Acquired;
  }

  /// Release one reentry level of rtId held by tid.
  void release(OwnershipRuntimeId rtId, std::thread::id tid = std::this_thread::get_id()) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = runtimes_.find(rtId);
    if (it == runtimes_.end() || it->second.state != OwnershipState::Owned ||
        it->second.owner != tid || it->second.depth == 0) {
      assert(false && "Illegal RuntimeOwnershipCoordinator::release");
      throw std::logic_error("Illegal RuntimeOwnershipCoordinator::release");
    }
    auto &slot = it->second;
    if (slot.depth > 1) {
      slot.depth -= 1;
      return;
    }
    slot.depth = 0;
    slot.owner = std::thread::id{};
    setStateLocked(slot, OwnershipState::Idle);
    if (!waitingOn_.empty()) {
      cv_.notify_all();
    }
  }

  /// Wait until rtId is Idle (if owned by another thread) and transition Idle -> Destroyed.
  void destroyRuntime(OwnershipRuntimeId rtId, std::thread::id tid = std::this_thread::get_id()) {
    std::unique_lock<std::mutex> lock(mu_);
    auto it = runtimes_.find(rtId);
    if (it == runtimes_.end() || it->second.state == OwnershipState::Destroyed) {
      return;
    }
    if (it->second.state == OwnershipState::Owned && it->second.owner == tid) {
      assert(false && "Cannot destroy runtime while holding its ownership on the same thread");
      throw std::logic_error("Cannot destroy runtime while holding its ownership on the same thread");
    }
    cv_.wait(lock, [&]() {
      auto cur = runtimes_.find(rtId);
      return cur == runtimes_.end() || cur->second.state != OwnershipState::Owned;
    });
    auto after = runtimes_.find(rtId);
    if (after != runtimes_.end() && after->second.state == OwnershipState::Idle) {
      setStateLocked(after->second, OwnershipState::Destroyed);
      cv_.notify_all();
    }
  }

  OwnershipState stateOf(OwnershipRuntimeId rtId) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = runtimes_.find(rtId);
    if (it == runtimes_.end()) return OwnershipState::Destroyed;
    return it->second.state;
  }

  uint32_t depthOf(OwnershipRuntimeId rtId) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = runtimes_.find(rtId);
    if (it == runtimes_.end()) return 0;
    return it->second.depth;
  }

  bool isOwnedByCurrentThread(OwnershipRuntimeId rtId) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = runtimes_.find(rtId);
    return it != runtimes_.end() && it->second.state == OwnershipState::Owned &&
        it->second.owner == std::this_thread::get_id();
  }

 private:
  struct RuntimeSlot {
    OwnershipState state = OwnershipState::Idle;
    std::thread::id owner{};
    uint32_t depth = 0;
  };

  void setStateLocked(RuntimeSlot &slot, OwnershipState next) {
    if (!isLegalTransition(slot.state, next)) {
      assert(false && "Illegal OwnershipState transition");
      throw std::logic_error("Illegal OwnershipState transition");
    }
    slot.state = next;
  }

  bool wouldDeadlockLocked(std::thread::id requester, OwnershipRuntimeId targetRt) const {
    auto it = runtimes_.find(targetRt);
    if (it == runtimes_.end() || it->second.state != OwnershipState::Owned) {
      return false;
    }
    std::thread::id cur = it->second.owner;
    size_t fuel = runtimes_.size() + waitingOn_.size() + 1;
    while (cur != std::thread::id{} && fuel-- > 0) {
      if (cur == requester) return true;
      auto wit = waitingOn_.find(cur);
      if (wit == waitingOn_.end()) return false;
      auto rit = runtimes_.find(wit->second);
      if (rit == runtimes_.end() || rit->second.state != OwnershipState::Owned) return false;
      cur = rit->second.owner;
    }
    return false;
  }

  mutable std::mutex mu_;
  std::condition_variable cv_;
  OwnershipRuntimeId nextId_ = 1;
  std::unordered_map<OwnershipRuntimeId, RuntimeSlot> runtimes_;
  std::unordered_map<std::thread::id, OwnershipRuntimeId> waitingOn_;
};

class ScopedRuntimeOwnership {
 public:
  ScopedRuntimeOwnership(RuntimeOwnershipCoordinator &coord, OwnershipRuntimeId rtId)
      : coord_(coord), rtId_(rtId), status_(coord.acquire(rtId)) {}

  ~ScopedRuntimeOwnership() {
    if (status_ == AcquireStatus::Acquired) {
      coord_.release(rtId_);
    }
  }

  ScopedRuntimeOwnership(const ScopedRuntimeOwnership &) = delete;
  ScopedRuntimeOwnership &operator=(const ScopedRuntimeOwnership &) = delete;

  AcquireStatus status() const noexcept { return status_; }
  bool acquired() const noexcept { return status_ == AcquireStatus::Acquired; }

 private:
  RuntimeOwnershipCoordinator &coord_;
  OwnershipRuntimeId rtId_;
  AcquireStatus status_;
};

} // namespace worklets
