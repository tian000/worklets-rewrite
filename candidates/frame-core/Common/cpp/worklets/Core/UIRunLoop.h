#pragma once

#include <jsi/jsi.h>
#include <worklets/Compat/StableApi.h>
#include <worklets/Core/GuardedRuntime.h>
#include <worklets/StateMachines/RunLoopMachine.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace worklets {

/// UI & Worker Runtime Run Loop backed by RunLoopMachine (specs/run-loop/RunLoop.tla).
/// Uses a single priority-ordered timer dispatcher thread + unified macrotask queue
/// so setTimeout / setImmediate / setInterval preserve exact (dueTime, seq) ordering.
class UIRunLoop : public std::enable_shared_from_this<UIRunLoop> {
 public:
  using ScheduleUIFn = std::function<void(std::function<void()>)>;
  using SchedulePlatformFrameFn = std::function<void(std::function<void(double)>)>;
  using ConsoleLogFn = std::function<void(const std::string &level, const std::string &msg)>;
  using ConsoleForwardFn = std::function<void(
      facebook::jsi::Runtime &rt,
      const std::string &level,
      const facebook::jsi::Value *args,
      size_t count)>;
  using ErrorReportFn = std::function<void(facebook::jsi::Runtime &rt, const facebook::jsi::JSError &err)>;

  using PerfNowFn = std::function<double()>;

  explicit UIRunLoop(ScheduleUIFn scheduleUI, SchedulePlatformFrameFn platformFrame = nullptr)
      : scheduleUI_(std::move(scheduleUI)),
        platformFrame_(std::move(platformFrame)),
        startTime_(std::chrono::steady_clock::now()) {}

  void setClockProviders(PerfNowFn perfNow, PerfNowFn timerTimestamp) {
    perfNowFn_ = std::move(perfNow);
    timerTimestampFn_ = std::move(timerTimestamp);
  }

  ~UIRunLoop() {
    halt();
  }

  double nowMs() const {
    double ms = perfNowFn_
        ? perfNowFn_()
        : std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count();
    if (slowAnimations_.load(std::memory_order_relaxed)) {
      return ms / 10.0;
    }
    return ms;
  }

  uint64_t beginRootTask() noexcept {
    return currentRootTaskId_.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  uint64_t currentRootTaskId() const noexcept {
    return currentRootTaskId_.load(std::memory_order_relaxed);
  }

  bool toggleSlowAnimations(bool isSlow) {
    slowAnimations_.store(isSlow, std::memory_order_relaxed);
    return isSlow;
  }

  void installExternalRAF(const RequestAnimationFrameHostFunction &rafFn) {
    std::lock_guard<std::mutex> lock(mu_);
    externalRAF_ = rafFn;
  }

  void setConsoleHandler(ConsoleLogFn fn) {
    consoleFn_ = std::move(fn);
  }

  void setConsoleForwarder(ConsoleForwardFn fn) {
    consoleForwarder_ = std::move(fn);
  }

  void setErrorReporter(ErrorReportFn fn) {
    errorReporter_ = std::move(fn);
  }

  /// Install runtime globals required by docs/INTERFACE.md §3.
  void installGlobals(facebook::jsi::Runtime &rt, bool isUI) {
    isUI_ = isUI;
    rt_ = &rt;
    auto self = shared_from_this();

    // performance.now()
    {
      auto perf = facebook::jsi::Object(rt);
      perf.setProperty(
          rt,
          "now",
          facebook::jsi::Function::createFromHostFunction(
              rt,
              facebook::jsi::PropNameID::forAscii(rt, "now"),
              0,
              [self](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *, size_t) {
                return facebook::jsi::Value(self->nowMs());
              }));
      rt.global().setProperty(rt, "performance", perf);
    }

    // __getRootTaskId (used by microtaskDrains tests)
    rt.global().setProperty(
        rt,
        "__getRootTaskId",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "__getRootTaskId"),
            0,
            [self](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *, size_t) {
              return facebook::jsi::Value(static_cast<double>(self->currentRootTaskId()));
            }));

    // _getTimerTimestamp (used by UI Runtime timer clock test)
    rt.global().setProperty(
        rt,
        "_getTimerTimestamp",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "_getTimerTimestamp"),
            0,
            [self](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *, size_t) {
              if (self->timerTimestampFn_) {
                return facebook::jsi::Value(self->timerTimestampFn_());
              }
              return facebook::jsi::Value(self->nowMs());
            }));

    // queueMicrotask
    rt.global().setProperty(
        rt,
        "queueMicrotask",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "queueMicrotask"),
            1,
            [self](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
              if (count >= 1 && args[0].isObject() && args[0].asObject(r).isFunction(r)) {
                auto fn = std::make_shared<facebook::jsi::Function>(args[0].asObject(r).asFunction(r));
                std::lock_guard<std::mutex> lock(self->mu_);
                if (!self->machine_.isHalted()) {
                  self->microtasks_.push_back(std::move(fn));
                }
              }
              return facebook::jsi::Value::undefined();
            }));

    // console (log, warn, error, info, debug)
    {
      auto consoleObj = facebook::jsi::Object(rt);
      for (const char *lvl : {"log", "warn", "error", "info", "debug"}) {
        std::string level = lvl;
        consoleObj.setProperty(
            rt,
            lvl,
            facebook::jsi::Function::createFromHostFunction(
                rt,
                facebook::jsi::PropNameID::forAscii(rt, lvl),
                1,
                [self, level](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
                  if (self->consoleForwarder_) {
                    self->consoleForwarder_(r, level, args, count);
                  } else if (self->consoleFn_) {
                    std::string msg;
                    for (size_t i = 0; i < count; ++i) {
                      if (i > 0) msg += " ";
                      msg += JSIValueToStdString(r, args[i]);
                    }
                    self->consoleFn_(level, msg);
                  }
                  return facebook::jsi::Value::undefined();
                }));
      }
      rt.global().setProperty(rt, "console", consoleObj);
    }

    if (isUI) {
      rt.global().setProperty(
          rt,
          "_getAnimationTimestamp",
          facebook::jsi::Function::createFromHostFunction(
              rt,
              facebook::jsi::PropNameID::forAscii(rt, "_getAnimationTimestamp"),
              0,
              [self](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *, size_t) {
                double ts = self->currentFrameTimestamp_.load(std::memory_order_relaxed);
                return facebook::jsi::Value(ts > 0.0 ? ts : self->nowMs());
              }));

      rt.global().setProperty(
          rt,
          "__nativeRequestAnimationFrame",
          facebook::jsi::Function::createFromHostFunction(
              rt,
              facebook::jsi::PropNameID::forAscii(rt, "__nativeRequestAnimationFrame"),
              1,
              [self](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
                if (count < 1 || !args[0].isObject() || !args[0].asObject(r).isFunction(r)) {
                  return facebook::jsi::Value::undefined();
                }
                auto cbFn = std::make_shared<facebook::jsi::Function>(args[0].asObject(r).asFunction(r));
                RequestAnimationFrameHostFunction extRaf;
                {
                  std::lock_guard<std::mutex> lock(self->mu_);
                  extRaf = self->externalRAF_;
                }
                if (extRaf) {
                  extRaf(r, args[0]);
                } else if (self->platformFrame_) {
                  self->platformFrame_([self, cbFn, &r](double ts) {
                    try {
                      cbFn->call(r, facebook::jsi::Value(ts > 0 ? ts : self->nowMs()));
                    } catch (const facebook::jsi::JSError &e) {
                      if (self->errorReporter_) self->errorReporter_(r, e);
                    } catch (...) {
                    }
                  });
                } else {
                  std::thread([self, cbFn, &r]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
                    if (self->scheduleUI_) {
                      self->scheduleUI_([self, cbFn, &r]() {
                        try {
                          cbFn->call(r, facebook::jsi::Value(self->nowMs()));
                        } catch (...) {
                        }
                      });
                    }
                  }).detach();
                }
                return facebook::jsi::Value::undefined();
              }));
    }

    // requestAnimationFrame
    rt.global().setProperty(
        rt,
        "requestAnimationFrame",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "requestAnimationFrame"),
            1,
            [self](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
              if (count < 1 || !args[0].isObject() || !args[0].asObject(r).isFunction(r)) {
                return facebook::jsi::Value(0);
              }
              auto fn = std::make_shared<facebook::jsi::Function>(args[0].asObject(r).asFunction(r));
              int32_t id = 0;
              bool needRequest = false;
              RequestAnimationFrameHostFunction extRaf;
              {
                std::lock_guard<std::mutex> lock(self->mu_);
                if (self->machine_.isHalted()) return facebook::jsi::Value(0);
                id = ++self->nextRafId_;
                self->rafCallbacks_.push_back({id, std::move(fn)});
                if (!self->frameRequested_ && !self->paused_) {
                  self->frameRequested_ = true;
                  needRequest = true;
                  extRaf = self->externalRAF_;
                }
              }
              if (needRequest) {
                self->requestPlatformFrame(r, extRaf);
              }
              return facebook::jsi::Value(id);
            }));

    // cancelAnimationFrame
    rt.global().setProperty(
        rt,
        "cancelAnimationFrame",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "cancelAnimationFrame"),
            1,
            [self](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
              if (count >= 1 && args[0].isNumber()) {
                int32_t id = static_cast<int32_t>(args[0].asNumber());
                std::lock_guard<std::mutex> lock(self->mu_);
                self->cancelledRafIds_.insert(id);
                for (auto it = self->rafCallbacks_.begin(); it != self->rafCallbacks_.end(); ++it) {
                  if (it->id == id) {
                    self->rafCallbacks_.erase(it);
                    break;
                  }
                }
              }
              return facebook::jsi::Value::undefined();
            }));

    // requestAnimationFrameFinalizer (UI only)
    if (isUI) {
      rt.global().setProperty(
          rt,
          "requestAnimationFrameFinalizer",
          facebook::jsi::Function::createFromHostFunction(
              rt,
              facebook::jsi::PropNameID::forAscii(rt, "requestAnimationFrameFinalizer"),
              1,
              [self](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
                if (count >= 1 && args[0].isObject() && args[0].asObject(r).isFunction(r)) {
                  auto fn = std::make_shared<facebook::jsi::Function>(args[0].asObject(r).asFunction(r));
                  bool needRequest = false;
                  RequestAnimationFrameHostFunction extRaf;
                  {
                    std::lock_guard<std::mutex> lock(self->mu_);
                    if (self->machine_.isHalted()) return facebook::jsi::Value::undefined();
                    if (self->runningFinalizers_) {
                      self->nextFrameFinalizers_.push_back(std::move(fn));
                    } else {
                      self->rafFinalizers_.push_back(std::move(fn));
                    }
                    if (!self->frameRequested_ && !self->inFrame_) {
                      self->frameRequested_ = true;
                      needRequest = true;
                      extRaf = self->externalRAF_;
                    }
                  }
                  if (needRequest) {
                    self->requestPlatformFrame(r, extRaf);
                  }
                }
                return facebook::jsi::Value::undefined();
              }));
    }

    // Unified macrotask timers: setImmediate, setTimeout, setInterval
    rt.global().setProperty(
        rt,
        "setImmediate",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "setImmediate"),
            1,
            [self](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
              if (count < 1 || !args[0].isObject() || !args[0].asObject(r).isFunction(r)) {
                return facebook::jsi::Value(0);
              }
              return facebook::jsi::Value(self->scheduleTimer(r, args, count, 1, 0.0, false));
            }));

    rt.global().setProperty(
        rt,
        "clearImmediate",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "clearImmediate"),
            1,
            [self](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
              if (count >= 1 && args[0].isNumber()) {
                self->cancelTimer(static_cast<int32_t>(args[0].asNumber()));
              }
              return facebook::jsi::Value::undefined();
            }));

    rt.global().setProperty(
        rt,
        "setTimeout",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "setTimeout"),
            2,
            [self](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
              if (count < 1 || !args[0].isObject() || !args[0].asObject(r).isFunction(r)) {
                return facebook::jsi::Value(0);
              }
              double delayMs = (count >= 2 && args[1].isNumber()) ? std::max(0.0, args[1].asNumber()) : 0.0;
              return facebook::jsi::Value(self->scheduleTimer(r, args, count, 2, delayMs, false));
            }));

    rt.global().setProperty(
        rt,
        "clearTimeout",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "clearTimeout"),
            1,
            [self](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
              if (count >= 1 && args[0].isNumber()) {
                self->cancelTimer(static_cast<int32_t>(args[0].asNumber()));
              }
              return facebook::jsi::Value::undefined();
            }));

    rt.global().setProperty(
        rt,
        "setInterval",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "setInterval"),
            2,
            [self](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
              if (count < 1 || !args[0].isObject() || !args[0].asObject(r).isFunction(r)) {
                return facebook::jsi::Value(0);
              }
              double intervalMs = (count >= 2 && args[1].isNumber()) ? std::max(0.0, args[1].asNumber()) : 0.0;
              return facebook::jsi::Value(self->scheduleTimer(r, args, count, 2, intervalMs, true));
            }));

    rt.global().setProperty(
        rt,
        "clearInterval",
        facebook::jsi::Function::createFromHostFunction(
            rt,
            facebook::jsi::PropNameID::forAscii(rt, "clearInterval"),
            1,
            [self](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
              if (count >= 1 && args[0].isNumber()) {
                self->cancelTimer(static_cast<int32_t>(args[0].asNumber()));
              }
              return facebook::jsi::Value::undefined();
            }));
  }

  void drainMicrotasks(facebook::jsi::Runtime &rt) {
    for (int guard = 0; guard < 1000; ++guard) {
      std::deque<std::shared_ptr<facebook::jsi::Function>> batch;
      {
        std::lock_guard<std::mutex> lock(mu_);
        if (microtasks_.empty() || machine_.isHalted()) break;
        batch.swap(microtasks_);
      }
      for (auto &fn : batch) {
        try {
          fn->call(rt);
        } catch (const facebook::jsi::JSError &e) {
          if (errorReporter_) errorReporter_(rt, e);
        } catch (...) {
        }
      }
      rt.drainMicrotasks();
    }
    rt.drainMicrotasks();
  }

  void onAnimationFrame(facebook::jsi::Runtime &rt, double timestampMs) {
    std::unique_ptr<ScopedGuardedRuntimeAccess> outerGuard;
    if (auto *grt = dynamic_cast<GuardedRuntime *>(&rt)) {
      outerGuard = std::make_unique<ScopedGuardedRuntimeAccess>(*grt);
    }
    std::vector<RafEntry> callbacks;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (machine_.isHalted()) return;
      frameRequested_ = false;
      if (paused_) return;
      inFrame_ = true;
      cancelledRafIds_.clear();
      callbacks.swap(rafCallbacks_);
    }

    currentFrameTimestamp_.store(timestampMs, std::memory_order_relaxed);
    rt.global().setProperty(rt, "__frameTimestamp", facebook::jsi::Value(timestampMs));

    for (auto &entry : callbacks) {
      bool cancelled = false;
      {
        std::lock_guard<std::mutex> lock(mu_);
        cancelled = cancelledRafIds_.count(entry.id) > 0;
      }
      if (!cancelled && entry.fn) {
        try {
          entry.fn->call(rt, facebook::jsi::Value(timestampMs));
        } catch (const facebook::jsi::JSError &e) {
          if (errorReporter_) errorReporter_(rt, e);
        } catch (...) {
        }
        drainMicrotasks(rt);
      }
    }

    // Run finalizers AFTER all rAF callbacks (specs/run-loop/RunLoop.tla).
    std::vector<std::shared_ptr<facebook::jsi::Function>> finalizers;
    {
      std::lock_guard<std::mutex> lock(mu_);
      runningFinalizers_ = true;
      finalizers.swap(rafFinalizers_);
    }
    for (auto &fin : finalizers) {
      if (fin) {
        try {
          fin->call(rt);
        } catch (const facebook::jsi::JSError &e) {
          if (errorReporter_) errorReporter_(rt, e);
        } catch (...) {
        }
        drainMicrotasks(rt);
      }
    }

    bool needNextFrame = false;
    bool hasDeferredTimers = false;
    RequestAnimationFrameHostFunction extRaf;
    {
      std::lock_guard<std::mutex> lock(mu_);
      runningFinalizers_ = false;
      inFrame_ = false;
      for (auto &t : timers_) {
        t.afterRaf = false;
      }
      if (!nextFrameFinalizers_.empty()) {
        for (auto &f : nextFrameFinalizers_) rafFinalizers_.push_back(std::move(f));
        nextFrameFinalizers_.clear();
      }
      if ((!rafCallbacks_.empty() || !rafFinalizers_.empty()) && !frameRequested_ && !machine_.isHalted()) {
        frameRequested_ = true;
        needNextFrame = true;
        extRaf = externalRAF_;
      }
      hasDeferredTimers = !timers_.empty();
    }

    rt.global().setProperty(rt, "__frameTimestamp", facebook::jsi::Value::undefined());
    currentFrameTimestamp_.store(0.0, std::memory_order_relaxed);

    if (needNextFrame) {
      requestPlatformFrame(rt, extRaf);
    }
    if (hasDeferredTimers) {
      scheduleTimerDrainIfNeeded();
    }
  }

  void setPaused(bool paused) {
    bool shouldFlushFrame = false;
    bool shouldFlushTimers = false;
    RequestAnimationFrameHostFunction extRaf;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (paused_ == paused) return;
      paused_ = paused;
      if (!paused_ && !machine_.isHalted()) {
        if ((!rafCallbacks_.empty() || !rafFinalizers_.empty()) && !frameRequested_) {
          frameRequested_ = true;
          shouldFlushFrame = true;
          extRaf = externalRAF_;
        }
        if (!timers_.empty()) {
          shouldFlushTimers = true;
        }
      }
    }
    if (shouldFlushFrame && rt_ && scheduleUI_) {
      auto self = shared_from_this();
      scheduleUI_([self, extRaf]() {
        if (self->rt_) self->requestPlatformFrame(*self->rt_, extRaf);
      });
    }
    if (shouldFlushTimers) {
      timerCv_.notify_all();
      scheduleTimerDrainIfNeeded();
    }
  }

  void halt() {
    std::thread toJoin;
    {
      std::lock_guard<std::mutex> lock(mu_);
      rafCallbacks_.clear();
      rafFinalizers_.clear();
      nextFrameFinalizers_.clear();
      microtasks_.clear();
      timers_.clear();
      cancelledTimers_.clear();
      frameRequested_ = false;
      timerStop_ = true;
      if (machine_.state() == RunLoopState::Idle) {
        machine_.transition(RunLoopEvent::Halt);
      }
      if (timerThread_.joinable() && timerThread_.get_id() != std::this_thread::get_id()) {
        toJoin = std::move(timerThread_);
      }
    }
    timerCv_.notify_all();
    if (toJoin.joinable()) {
      toJoin.join();
    }
  }

 private:
  struct RafEntry {
    int32_t id = 0;
    std::shared_ptr<facebook::jsi::Function> fn;
  };

  struct TimerEntry {
    int32_t id = 0;
    uint64_t seq = 0;
    std::chrono::steady_clock::time_point due;
    double intervalMs = 0.0;
    bool repeat = false;
    bool afterRaf = false;
    std::shared_ptr<facebook::jsi::Function> fn;
    std::shared_ptr<std::vector<facebook::jsi::Value>> args;
  };

  int32_t scheduleTimer(
      facebook::jsi::Runtime &r,
      const facebook::jsi::Value *args,
      size_t count,
      size_t firstExtraArg,
      double delayMs,
      bool repeat) {
    auto fn = std::make_shared<facebook::jsi::Function>(args[0].asObject(r).asFunction(r));
    auto extraArgs = std::make_shared<std::vector<facebook::jsi::Value>>();
    for (size_t i = firstExtraArg; i < count; ++i) {
      extraArgs->push_back(facebook::jsi::Value(r, args[i]));
    }
    auto now = std::chrono::steady_clock::now();
    auto due = (delayMs > 0.0)
        ? now + std::chrono::microseconds(static_cast<int64_t>(delayMs * 1000.0))
        : now;

    int32_t id = 0;
    bool immediateWake = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (machine_.isHalted()) return 0;
      id = ++nextTimerId_;
      uint64_t seq = ++nextTimerSeq_;
      bool deferForUIRaf = isUI_ && frameRequested_ && !rafCallbacks_.empty();
      timers_.push_back(TimerEntry{id, seq, due, delayMs, repeat, deferForUIRaf, std::move(fn), std::move(extraArgs)});

      if (!paused_ && delayMs <= 0.0 && !deferForUIRaf) {
        if (!timerDrainScheduled_) {
          timerDrainScheduled_ = true;
          immediateWake = true;
        }
      } else if (delayMs > 0.0) {
        ensureTimerThreadLocked();
      }
    }
    if (immediateWake) {
      postTimerDrain();
    } else if (delayMs > 0.0) {
      timerCv_.notify_one();
    }
    return id;
  }

  void cancelTimer(int32_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    cancelledTimers_.insert(id);
    timers_.erase(
        std::remove_if(timers_.begin(), timers_.end(), [id](const TimerEntry &e) { return e.id == id; }),
        timers_.end());
  }

  void ensureTimerThreadLocked() {
    if (timerThreadStarted_) return;
    timerThreadStarted_ = true;
    auto weakSelf = weak_from_this();
    timerThread_ = std::thread([weakSelf]() {
      while (true) {
        auto self = weakSelf.lock();
        if (!self) return;
        bool shouldPost = false;
        {
          std::unique_lock<std::mutex> lock(self->mu_);
          if (self->timerStop_ || self->machine_.isHalted()) return;
          if (self->timers_.empty()) {
            self->timerCv_.wait(lock, [&]() {
              return self->timerStop_ || self->machine_.isHalted() || !self->timers_.empty();
            });
            continue;
          }
          auto earliest = self->timers_[0].due;
          for (const auto &t : self->timers_) {
            if (t.due < earliest) earliest = t.due;
          }
          auto now = std::chrono::steady_clock::now();
          if (earliest > now) {
            self->timerCv_.wait_until(lock, earliest);
            continue;
          }
          if (!self->timerDrainScheduled_) {
            self->timerDrainScheduled_ = true;
            shouldPost = true;
          }
        }
        if (shouldPost) {
          self->postTimerDrain();
          // Brief yield so the owner thread can pop due timers before we loop
          std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
      }
    });
  }

  void scheduleTimerDrainIfNeeded() {
    bool wake = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (!timers_.empty() && !timerDrainScheduled_ && !machine_.isHalted()) {
        auto now = std::chrono::steady_clock::now();
        bool anyDue = false;
        for (const auto &t : timers_) {
          if (t.due <= now) {
            anyDue = true;
            break;
          }
        }
        if (anyDue) {
          timerDrainScheduled_ = true;
          wake = true;
        }
      }
    }
    if (wake) postTimerDrain();
  }

  void postTimerDrain() {
    if (!scheduleUI_) return;
    auto self = shared_from_this();
    scheduleUI_([self]() { self->drainDueTimers(); });
  }

  void drainDueTimers() {
    if (!rt_) return;
    auto &r = *rt_;
    std::vector<TimerEntry> dueBatch;
    auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> lock(mu_);
      timerDrainScheduled_ = false;
      if (machine_.isHalted() || paused_) return;
      // Extract all due timers and sort strictly by (due, seq)
      std::vector<TimerEntry> remaining;
      for (auto &t : timers_) {
        if (t.due <= now && !t.afterRaf) {
          dueBatch.push_back(std::move(t));
        } else {
          remaining.push_back(std::move(t));
        }
      }
      timers_.swap(remaining);
    }
    if (dueBatch.empty()) return;

    std::sort(dueBatch.begin(), dueBatch.end(), [](const TimerEntry &a, const TimerEntry &b) {
      if (a.due != b.due) return a.due < b.due;
      return a.seq < b.seq;
    });

    std::vector<TimerEntry> rescheduled;
    for (auto &t : dueBatch) {
      bool cancelled = false;
      {
        std::lock_guard<std::mutex> lock(mu_);
        cancelled = cancelledTimers_.count(t.id) > 0 || machine_.isHalted();
      }
      if (cancelled) continue;
      if (t.fn) {
        try {
          t.fn->call(r, static_cast<const facebook::jsi::Value *>(t.args->data()), t.args->size());
        } catch (const facebook::jsi::JSError &e) {
          if (errorReporter_) errorReporter_(r, e);
        } catch (...) {
        }
        drainMicrotasks(r);
      }
      // Re-check cancellation after callback (clearInterval inside the callback)
      if (t.repeat) {
        std::lock_guard<std::mutex> lock(mu_);
        if (cancelledTimers_.count(t.id) == 0 && !machine_.isHalted()) {
          auto nextNow = std::chrono::steady_clock::now();
          t.due = (t.intervalMs > 0.0)
              ? nextNow + std::chrono::microseconds(static_cast<int64_t>(t.intervalMs * 1000.0))
              : nextNow + std::chrono::milliseconds(1);
          t.seq = ++nextTimerSeq_;
          rescheduled.push_back(std::move(t));
        }
      }
    }

    if (!rescheduled.empty()) {
      {
        std::lock_guard<std::mutex> lock(mu_);
        if (!machine_.isHalted()) {
          for (auto &t : rescheduled) timers_.push_back(std::move(t));
          ensureTimerThreadLocked();
        }
      }
      timerCv_.notify_one();
    }
  }

  void requestPlatformFrame(facebook::jsi::Runtime &rt, const RequestAnimationFrameHostFunction &extRaf) {
    auto self = shared_from_this();
    auto nativeRafVal = rt.global().getProperty(rt, "__nativeRequestAnimationFrame");
    if (nativeRafVal.isObject() && nativeRafVal.asObject(rt).isFunction(rt)) {
      auto cb = facebook::jsi::Function::createFromHostFunction(
          rt,
          facebook::jsi::PropNameID::forAscii(rt, "onFrame"),
          1,
          [self](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
            double ts = (count >= 1 && args[0].isNumber()) ? args[0].asNumber() : self->nowMs();
            self->onAnimationFrame(r, ts);
            return facebook::jsi::Value::undefined();
          });
      nativeRafVal.asObject(rt).asFunction(rt).call(rt, facebook::jsi::Value(rt, cb));
      return;
    }
    if (extRaf) {
      auto cb = facebook::jsi::Function::createFromHostFunction(
          rt,
          facebook::jsi::PropNameID::forAscii(rt, "onFrame"),
          1,
          [self](facebook::jsi::Runtime &r, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
            double ts = (count >= 1 && args[0].isNumber()) ? args[0].asNumber() : self->nowMs();
            self->onAnimationFrame(r, ts);
            return facebook::jsi::Value::undefined();
          });
      extRaf(rt, facebook::jsi::Value(rt, cb));
      return;
    }
    if (platformFrame_) {
      platformFrame_([self, &rt](double ts) {
        self->onAnimationFrame(rt, ts > 0 ? ts : self->nowMs());
      });
      return;
    }
    std::thread([self, &rt]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
      if (self->scheduleUI_) {
        self->scheduleUI_([self, &rt]() {
          self->onAnimationFrame(rt, self->nowMs());
        });
      }
    }).detach();
  }

  ScheduleUIFn scheduleUI_;
  SchedulePlatformFrameFn platformFrame_;
  ConsoleLogFn consoleFn_;
  ConsoleForwardFn consoleForwarder_;
  ErrorReportFn errorReporter_;
  PerfNowFn perfNowFn_;
  PerfNowFn timerTimestampFn_;
  std::chrono::steady_clock::time_point startTime_;
  std::atomic<bool> slowAnimations_{false};
  std::atomic<double> currentFrameTimestamp_{0.0};
  std::atomic<uint64_t> currentRootTaskId_{1};
  bool isUI_ = false;
  facebook::jsi::Runtime *rt_ = nullptr;

  std::mutex mu_;
  std::condition_variable timerCv_;
  RunLoopMachine machine_;
  int32_t nextRafId_ = 0;
  int32_t nextTimerId_ = 0;
  uint64_t nextTimerSeq_ = 0;
  bool frameRequested_ = false;
  bool paused_ = false;
  bool inFrame_ = false;
  bool runningFinalizers_ = false;
  bool timerDrainScheduled_ = false;
  bool timerThreadStarted_ = false;
  bool timerStop_ = false;
  RequestAnimationFrameHostFunction externalRAF_;
  std::vector<RafEntry> rafCallbacks_;
  std::unordered_set<int32_t> cancelledRafIds_;
  std::vector<std::shared_ptr<facebook::jsi::Function>> rafFinalizers_;
  std::vector<std::shared_ptr<facebook::jsi::Function>> nextFrameFinalizers_;
  std::deque<std::shared_ptr<facebook::jsi::Function>> microtasks_;
  std::vector<TimerEntry> timers_;
  std::unordered_set<int32_t> cancelledTimers_;
  std::thread timerThread_;
};

} // namespace worklets
