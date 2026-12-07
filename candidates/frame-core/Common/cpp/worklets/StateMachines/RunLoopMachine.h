#pragma once

#include <worklets/Core/ThreadSafety.h>

#include <cassert>
#include <cstdint>
#include <mutex>
#include <stdexcept>

namespace worklets {

/// Mirrors specs/run-loop/RunLoop.tla (P1).
enum class RunLoopState : uint8_t {
  Idle,
  RunningJob,
  DrainingMicro,
  RunningFrame,
  RunningFinal,
  Halted,
};

enum class RunLoopEvent : uint8_t {
  BeginJob,
  EndJob,
  DrainMicrotask,
  BeginFrame,
  EndFrameCallbacks,
  EndFrameFinalizers,
  Halt,
};

class RunLoopMachine {
 public:
  static constexpr bool isLegalTransition(RunLoopState from, RunLoopState to) noexcept {
    if (from == to) return true;
    switch (from) {
      case RunLoopState::Idle:
        return to == RunLoopState::RunningJob || to == RunLoopState::RunningFrame ||
            to == RunLoopState::Halted;
      case RunLoopState::RunningJob:
        return to == RunLoopState::DrainingMicro || to == RunLoopState::Idle;
      case RunLoopState::DrainingMicro:
        return to == RunLoopState::Idle;
      case RunLoopState::RunningFrame:
        return to == RunLoopState::RunningFinal || to == RunLoopState::DrainingMicro ||
            to == RunLoopState::Idle;
      case RunLoopState::RunningFinal:
        return to == RunLoopState::DrainingMicro || to == RunLoopState::Idle;
      case RunLoopState::Halted:
        return false;
    }
    return false;
  }

  RunLoopState state() const {
    MutexLock lock(mu_);
    return state_;
  }

  bool isHalted() const { return state() == RunLoopState::Halted; }

  void transition(RunLoopEvent event, bool hasMicrotasks = false, bool hasFinalizers = false) {
    MutexLock lock(mu_);
    switch (event) {
      case RunLoopEvent::BeginJob:
        if (state_ != RunLoopState::Idle) throw std::logic_error("Illegal BeginJob");
        setStateLocked(RunLoopState::RunningJob);
        break;
      case RunLoopEvent::EndJob:
        if (state_ != RunLoopState::RunningJob) throw std::logic_error("Illegal EndJob");
        setStateLocked(hasMicrotasks ? RunLoopState::DrainingMicro : RunLoopState::Idle);
        break;
      case RunLoopEvent::DrainMicrotask:
        if (state_ != RunLoopState::DrainingMicro) throw std::logic_error("Illegal DrainMicrotask");
        if (!hasMicrotasks) setStateLocked(RunLoopState::Idle);
        break;
      case RunLoopEvent::BeginFrame:
        if (state_ != RunLoopState::Idle) throw std::logic_error("Illegal BeginFrame");
        setStateLocked(RunLoopState::RunningFrame);
        break;
      case RunLoopEvent::EndFrameCallbacks:
        if (state_ != RunLoopState::RunningFrame) throw std::logic_error("Illegal EndFrameCallbacks");
        if (hasFinalizers) {
          setStateLocked(RunLoopState::RunningFinal);
        } else if (hasMicrotasks) {
          setStateLocked(RunLoopState::DrainingMicro);
        } else {
          setStateLocked(RunLoopState::Idle);
        }
        break;
      case RunLoopEvent::EndFrameFinalizers:
        if (state_ != RunLoopState::RunningFinal) throw std::logic_error("Illegal EndFrameFinalizers");
        setStateLocked(hasMicrotasks ? RunLoopState::DrainingMicro : RunLoopState::Idle);
        break;
      case RunLoopEvent::Halt:
        if (state_ == RunLoopState::Halted) return;
        if (state_ != RunLoopState::Idle) throw std::logic_error("Illegal Halt while active");
        setStateLocked(RunLoopState::Halted);
        break;
    }
  }

 private:
  void setStateLocked(RunLoopState next) FC_REQUIRES(mu_) {
    if (!isLegalTransition(state_, next)) {
      assert(false && "Illegal RunLoopState transition");
      throw std::logic_error("Illegal RunLoopState transition");
    }
    state_ = next;
  }

  mutable Mutex mu_;
  RunLoopState state_ FC_GUARDED_BY(mu_) = RunLoopState::Idle;
};

} // namespace worklets
