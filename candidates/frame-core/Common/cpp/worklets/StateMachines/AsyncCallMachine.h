#pragma once

#include <worklets/Core/ThreadSafety.h>

#include <cassert>
#include <cstdint>
#include <mutex>
#include <stdexcept>

namespace worklets {

/// Mirrors specs/async-call/AsyncCall.tla (P1).
enum class AsyncCallState : uint8_t {
  Pending,
  Running,
  Settling,
  Settled,
  Dropped,
};

enum class AsyncCallEvent : uint8_t {
  StartRun,
  FinishRun,
  TargetAbortOrDestroy,
  SettleOnCaller,
  CallerDestroyOrReload,
};

struct AsyncCallTransitionResult {
  bool accepted = false;
  bool shouldPostSettle = false;
  bool shouldExecuteSettle = false;
  bool shouldReleasePromise = false;
  AsyncCallState prevState = AsyncCallState::Pending;
  AsyncCallState nextState = AsyncCallState::Pending;
};

class AsyncCallMachine {
 public:
  static constexpr bool isLegalTransition(AsyncCallState from, AsyncCallState to) noexcept {
    if (from == to) return true;
    switch (from) {
      case AsyncCallState::Pending:
        return to == AsyncCallState::Running || to == AsyncCallState::Settling ||
            to == AsyncCallState::Dropped;
      case AsyncCallState::Running:
        return to == AsyncCallState::Settling || to == AsyncCallState::Dropped;
      case AsyncCallState::Settling:
        return to == AsyncCallState::Settled || to == AsyncCallState::Dropped;
      case AsyncCallState::Settled:
      case AsyncCallState::Dropped:
        return false;
    }
    return false;
  }

  static constexpr bool isTerminalState(AsyncCallState s) noexcept {
    return s == AsyncCallState::Settled || s == AsyncCallState::Dropped;
  }

  AsyncCallState state() const {
    MutexLock lock(mu_);
    return state_;
  }

  bool isTerminal() const { return isTerminalState(state()); }

  AsyncCallTransitionResult apply(AsyncCallEvent event, bool callerAlive = true) {
    MutexLock lock(mu_);
    AsyncCallTransitionResult res;
    res.prevState = state_;

    switch (event) {
      case AsyncCallEvent::StartRun: {
        if (state_ == AsyncCallState::Pending) {
          setStateLocked(AsyncCallState::Running);
          res.accepted = true;
        }
        break;
      }

      case AsyncCallEvent::FinishRun: {
        if (state_ == AsyncCallState::Running) {
          if (callerAlive) {
            setStateLocked(AsyncCallState::Settling);
            res.shouldPostSettle = true;
          } else {
            setStateLocked(AsyncCallState::Dropped);
            res.shouldReleasePromise = true;
          }
          res.accepted = true;
        }
        break;
      }

      case AsyncCallEvent::TargetAbortOrDestroy: {
        if (state_ == AsyncCallState::Pending) {
          if (callerAlive) {
            setStateLocked(AsyncCallState::Settling);
            res.shouldPostSettle = true;
          } else {
            setStateLocked(AsyncCallState::Dropped);
            res.shouldReleasePromise = true;
          }
          res.accepted = true;
        }
        break;
      }

      case AsyncCallEvent::SettleOnCaller: {
        if (state_ == AsyncCallState::Settling) {
          if (callerAlive) {
            setStateLocked(AsyncCallState::Settled);
            res.shouldExecuteSettle = true;
          } else {
            setStateLocked(AsyncCallState::Dropped);
          }
          res.shouldReleasePromise = true;
          res.accepted = true;
        }
        break;
      }

      case AsyncCallEvent::CallerDestroyOrReload: {
        if (!isTerminalState(state_)) {
          setStateLocked(AsyncCallState::Dropped);
          res.shouldReleasePromise = true;
          res.accepted = true;
        }
        break;
      }
    }

    res.nextState = state_;
    return res;
  }

 private:
  void setStateLocked(AsyncCallState next) FC_REQUIRES(mu_) {
    if (!isLegalTransition(state_, next)) {
      assert(false && "Illegal AsyncCallState transition");
      throw std::logic_error("Illegal AsyncCallState transition");
    }
    state_ = next;
  }

  mutable Mutex mu_;
  AsyncCallState state_ FC_GUARDED_BY(mu_) = AsyncCallState::Pending;
};

} // namespace worklets
