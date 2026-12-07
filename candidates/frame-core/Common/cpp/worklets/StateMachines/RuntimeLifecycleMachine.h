#pragma once

#include <worklets/Core/ThreadSafety.h>

#include <cassert>
#include <cstdint>
#include <mutex>
#include <stdexcept>

namespace worklets {

/// Mirrors specs/runtime-lifecycle/RuntimeLifecycle.tla (P1).
/// One enum holds the entire lifecycle state; all predicates are derived from it.
enum class LifecycleState : uint8_t {
  Created,
  Running,
  Stopping,
  Destroyed,
};

enum class RuntimeVariant : uint8_t {
  Worker,
  UI,
  RN,
};

enum class LifecycleEvent : uint8_t {
  StartHost,
  Schedule,
  WorkerBeginJob,
  HostBeginJob,
  FinishJob,
  AbortOrTeardown,
  WorkerStop,
};

enum class ThreadStatus : uint8_t {
  None,
  Running,
  Exited,
};

struct LifecycleTransitionResult {
  bool accepted = false;
  bool shouldStartThread = false;
  bool shouldDestroyNow = false;
  LifecycleState prevState = LifecycleState::Created;
  LifecycleState nextState = LifecycleState::Created;
};

class RuntimeLifecycleMachine {
 public:
  explicit RuntimeLifecycleMachine(RuntimeVariant variant) : variant_(variant) {}

  static constexpr bool isLegalTransition(LifecycleState from, LifecycleState to) noexcept {
    if (from == to) return true;
    switch (from) {
      case LifecycleState::Created:
        return to == LifecycleState::Running || to == LifecycleState::Destroyed;
      case LifecycleState::Running:
        return to == LifecycleState::Stopping || to == LifecycleState::Destroyed;
      case LifecycleState::Stopping:
        return to == LifecycleState::Destroyed;
      case LifecycleState::Destroyed:
        return false;
    }
    return false;
  }

  static constexpr bool isAliveState(LifecycleState s) noexcept {
    return s == LifecycleState::Created || s == LifecycleState::Running;
  }

  static constexpr bool acceptsJobsState(LifecycleState s) noexcept {
    return s == LifecycleState::Created || s == LifecycleState::Running;
  }

  RuntimeVariant variant() const noexcept { return variant_; }

  LifecycleState state() const {
    MutexLock lock(mu_);
    return state_;
  }

  bool isAlive() const { return isAliveState(state()); }
  bool acceptsJobs() const { return acceptsJobsState(state()); }

  size_t queuedJobs() const {
    MutexLock lock(mu_);
    return jobs_;
  }

  ThreadStatus threadStatus() const {
    MutexLock lock(mu_);
    return thread_;
  }

  /// Single atomic transition function under the lifecycle lock.
  LifecycleTransitionResult apply(LifecycleEvent event) {
    MutexLock lock(mu_);
    LifecycleTransitionResult res;
    res.prevState = state_;

    switch (event) {
      case LifecycleEvent::StartHost: {
        if (variant_ == RuntimeVariant::Worker || state_ != LifecycleState::Created) {
          throw std::logic_error("Illegal LifecycleEvent::StartHost");
        }
        setStateLocked(LifecycleState::Running);
        res.accepted = true;
        break;
      }

      case LifecycleEvent::Schedule: {
        if (variant_ == RuntimeVariant::Worker) {
          if (acceptsJobsState(state_)) {
            jobs_ += 1;
            if (thread_ == ThreadStatus::None) {
              thread_ = ThreadStatus::Running;
              res.shouldStartThread = true;
            }
            setStateLocked(LifecycleState::Running);
            res.accepted = true;
          }
        } else {
          if (state_ == LifecycleState::Running) {
            jobs_ += 1;
            res.accepted = true;
          }
        }
        break;
      }

      case LifecycleEvent::WorkerBeginJob: {
        if (variant_ != RuntimeVariant::Worker || thread_ != ThreadStatus::Running ||
            state_ != LifecycleState::Running || jobs_ == 0 || inFlight_ != 0) {
          throw std::logic_error("Illegal LifecycleEvent::WorkerBeginJob");
        }
        jobs_ -= 1;
        inFlight_ = 1;
        res.accepted = true;
        break;
      }

      case LifecycleEvent::HostBeginJob: {
        if (variant_ == RuntimeVariant::Worker || state_ != LifecycleState::Running ||
            jobs_ == 0 || inFlight_ != 0) {
          throw std::logic_error("Illegal LifecycleEvent::HostBeginJob");
        }
        jobs_ -= 1;
        inFlight_ = 1;
        res.accepted = true;
        break;
      }

      case LifecycleEvent::FinishJob: {
        if (inFlight_ != 1) {
          throw std::logic_error("Illegal LifecycleEvent::FinishJob");
        }
        inFlight_ = 0;
        if (variant_ != RuntimeVariant::Worker && state_ == LifecycleState::Stopping) {
          setStateLocked(LifecycleState::Destroyed);
          res.shouldDestroyNow = true;
        }
        res.accepted = true;
        break;
      }

      case LifecycleEvent::AbortOrTeardown: {
        if (!isAliveState(state_)) {
          res.accepted = false;
          break;
        }
        jobs_ = 0;
        if (variant_ == RuntimeVariant::Worker) {
          if (thread_ == ThreadStatus::Running) {
            setStateLocked(LifecycleState::Stopping);
          } else {
            setStateLocked(LifecycleState::Destroyed);
            res.shouldDestroyNow = true;
          }
        } else {
          if (inFlight_ == 1) {
            setStateLocked(LifecycleState::Stopping);
          } else {
            setStateLocked(LifecycleState::Destroyed);
            res.shouldDestroyNow = true;
          }
        }
        res.accepted = true;
        break;
      }

      case LifecycleEvent::WorkerStop: {
        if (variant_ != RuntimeVariant::Worker || thread_ != ThreadStatus::Running ||
            state_ != LifecycleState::Stopping || inFlight_ != 0) {
          throw std::logic_error("Illegal LifecycleEvent::WorkerStop");
        }
        thread_ = ThreadStatus::Exited;
        setStateLocked(LifecycleState::Destroyed);
        res.accepted = true;
        res.shouldDestroyNow = true;
        break;
      }
    }

    res.nextState = state_;
    return res;
  }

 private:
  void setStateLocked(LifecycleState next) FC_REQUIRES(mu_) {
    if (!isLegalTransition(state_, next)) {
      assert(false && "Illegal LifecycleState transition");
      throw std::logic_error("Illegal LifecycleState transition");
    }
    state_ = next;
  }

  const RuntimeVariant variant_;
  mutable Mutex mu_;
  LifecycleState state_ FC_GUARDED_BY(mu_) = LifecycleState::Created;
  ThreadStatus thread_ FC_GUARDED_BY(mu_) = ThreadStatus::None;
  size_t jobs_ FC_GUARDED_BY(mu_) = 0;
  uint8_t inFlight_ FC_GUARDED_BY(mu_) = 0;
};

} // namespace worklets
