#pragma once

#include <worklets/Core/ThreadSafety.h>

#include <cassert>
#include <cstdint>
#include <mutex>
#include <stdexcept>

namespace worklets {

/// Mirrors specs/shareable-host/ShareableHost.tla (P1 & P3).
/// Host object brand holds a WEAK reference to the cell so when guests == 0,
/// there is no native ownership cycle and GC collects the host object cleanly.
enum class ShareableHostState : uint8_t {
  Unbound,
  Hosted,
  HostDead,
  Collected,
};

enum class ShareableHostEvent : uint8_t {
  HostOnFirstUse,
  CreateGuest,
  ReleaseGuest,
  CollectHostObject,
  CollectUnbound,
  DestroyHostRuntime,
};

class ShareableHostMachine {
 public:
  static constexpr bool isLegalTransition(ShareableHostState from, ShareableHostState to) noexcept {
    if (from == to) return true;
    switch (from) {
      case ShareableHostState::Unbound:
        return to == ShareableHostState::Hosted || to == ShareableHostState::HostDead ||
            to == ShareableHostState::Collected;
      case ShareableHostState::Hosted:
        return to == ShareableHostState::HostDead || to == ShareableHostState::Collected;
      case ShareableHostState::HostDead:
      case ShareableHostState::Collected:
        return false;
    }
    return false;
  }

  ShareableHostState state() const {
    MutexLock lock(mu_);
    return state_;
  }

  uint32_t guestCount() const {
    MutexLock lock(mu_);
    return guests_;
  }

  bool isHostAlive() const {
    MutexLock lock(mu_);
    return hostAlive_;
  }

  bool apply(ShareableHostEvent event) {
    MutexLock lock(mu_);
    switch (event) {
      case ShareableHostEvent::HostOnFirstUse:
        if (state_ != ShareableHostState::Unbound || !hostAlive_ || guests_ == 0) {
          return false;
        }
        setStateLocked(ShareableHostState::Hosted);
        return true;

      case ShareableHostEvent::CreateGuest:
        if (state_ != ShareableHostState::Unbound && state_ != ShareableHostState::Hosted) {
          return false;
        }
        if (guests_ == 0) return false;
        guests_ += 1;
        return true;

      case ShareableHostEvent::ReleaseGuest:
        if (guests_ == 0) return false;
        guests_ -= 1;
        return true;

      case ShareableHostEvent::CollectHostObject:
        if (state_ != ShareableHostState::Hosted || guests_ != 0) {
          return false;
        }
        setStateLocked(ShareableHostState::Collected);
        return true;

      case ShareableHostEvent::CollectUnbound:
        if (state_ != ShareableHostState::Unbound || guests_ != 0) {
          return false;
        }
        setStateLocked(ShareableHostState::Collected);
        return true;

      case ShareableHostEvent::DestroyHostRuntime:
        if (!hostAlive_) return false;
        hostAlive_ = false;
        if (state_ != ShareableHostState::Collected) {
          setStateLocked(ShareableHostState::HostDead);
        }
        return true;
    }
    return false;
  }

 private:
  void setStateLocked(ShareableHostState next) FC_REQUIRES(mu_) {
    if (!isLegalTransition(state_, next)) {
      assert(false && "Illegal ShareableHostState transition");
      throw std::logic_error("Illegal ShareableHostState transition");
    }
    state_ = next;
  }

  mutable Mutex mu_;
  ShareableHostState state_ FC_GUARDED_BY(mu_) = ShareableHostState::Unbound;
  bool hostAlive_ FC_GUARDED_BY(mu_) = true;
  uint32_t guests_ FC_GUARDED_BY(mu_) = 1;
};

} // namespace worklets
