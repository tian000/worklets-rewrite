#pragma once

#include <worklets/Core/ThreadSafety.h>

#include <cassert>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace worklets {

/// Mirrors specs/release-queue/ReleaseQueue.tla (P1 & P3).
/// Cross-runtime handle release queue with wake coalescing.
enum class ReleaseQueueState : uint8_t {
  Idle,
  WakeScheduled,
  Draining,
  Closed,
};

template <typename Item>
class ReleaseQueueMachine {
 public:
  static constexpr bool isLegalTransition(ReleaseQueueState from, ReleaseQueueState to) noexcept {
    if (from == to) return true;
    switch (from) {
      case ReleaseQueueState::Idle:
        return to == ReleaseQueueState::WakeScheduled || to == ReleaseQueueState::Closed;
      case ReleaseQueueState::WakeScheduled:
        return to == ReleaseQueueState::Draining || to == ReleaseQueueState::Closed;
      case ReleaseQueueState::Draining:
        return to == ReleaseQueueState::Idle || to == ReleaseQueueState::WakeScheduled ||
            to == ReleaseQueueState::Closed;
      case ReleaseQueueState::Closed:
        return false;
    }
    return false;
  }

  ReleaseQueueState state() const {
    MutexLock lock(mu_);
    return state_;
  }

  size_t pendingCount() const {
    MutexLock lock(mu_);
    return pending_.size();
  }

  bool push(Item item) {
    MutexLock lock(mu_);
    if (state_ == ReleaseQueueState::Closed) {
      return false;
    }
    pending_.push_back(std::move(item));
    if (state_ == ReleaseQueueState::Idle) {
      setStateLocked(ReleaseQueueState::WakeScheduled);
      return true;
    }
    return false;
  }

  std::vector<Item> drainStart() {
    MutexLock lock(mu_);
    if (state_ == ReleaseQueueState::Closed) {
      return {};
    }
    if (state_ != ReleaseQueueState::WakeScheduled) {
      assert(false && "Illegal ReleaseQueueMachine::drainStart");
      throw std::logic_error("Illegal ReleaseQueueMachine::drainStart");
    }
    setStateLocked(ReleaseQueueState::Draining);
    std::vector<Item> batch;
    batch.swap(pending_);
    return batch;
  }

  bool drainComplete() {
    MutexLock lock(mu_);
    if (state_ == ReleaseQueueState::Closed) {
      return false;
    }
    if (state_ != ReleaseQueueState::Draining) {
      assert(false && "Illegal ReleaseQueueMachine::drainComplete");
      throw std::logic_error("Illegal ReleaseQueueMachine::drainComplete");
    }
    if (!pending_.empty()) {
      setStateLocked(ReleaseQueueState::WakeScheduled);
      return true;
    }
    setStateLocked(ReleaseQueueState::Idle);
    return false;
  }

  void close() {
    MutexLock lock(mu_);
    if (state_ == ReleaseQueueState::Closed) return;
    pending_.clear();
    setStateLocked(ReleaseQueueState::Closed);
  }

 private:
  void setStateLocked(ReleaseQueueState next) FC_REQUIRES(mu_) {
    if (!isLegalTransition(state_, next)) {
      assert(false && "Illegal ReleaseQueueState transition");
      throw std::logic_error("Illegal ReleaseQueueState transition");
    }
    state_ = next;
  }

  mutable Mutex mu_;
  ReleaseQueueState state_ FC_GUARDED_BY(mu_) = ReleaseQueueState::Idle;
  std::vector<Item> pending_ FC_GUARDED_BY(mu_);
};

} // namespace worklets
