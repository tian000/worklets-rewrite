#pragma once

#include <jsi/jsi.h>
#include <worklets/Core/Frame.h>
#include <worklets/Core/GuardedRuntime.h>
#include <worklets/StateMachines/AsyncCallMachine.h>
#include <worklets/StateMachines/ReleaseQueueMachine.h>
#include <worklets/StateMachines/RuntimeLifecycleMachine.h>
#include <worklets/StateMachines/RuntimeOwnershipMachine.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace worklets {

struct CapturedJSError {
  bool hasError = false;
  std::string name = "Error";
  std::string message;
  std::string stack;
};

inline CapturedJSError captureJSError(facebook::jsi::Runtime &rt, const facebook::jsi::JSError &err) {
  CapturedJSError out;
  out.hasError = true;
  out.message = err.getMessage();
  out.stack = err.getStack();
  try {
    const auto &val = err.value();
    if (val.isObject()) {
      auto obj = val.asObject(rt);
      if (obj.hasProperty(rt, "name")) {
        auto n = obj.getProperty(rt, "name");
        if (n.isString()) out.name = n.asString(rt).utf8(rt);
      }
      if (obj.hasProperty(rt, "message")) {
        auto m = obj.getProperty(rt, "message");
        if (m.isString()) out.message = m.asString(rt).utf8(rt);
      }
    }
  } catch (...) {
  }
  return out;
}

inline facebook::jsi::Value makeJSErrorObject(facebook::jsi::Runtime &rt, const CapturedJSError &err) {
  facebook::jsi::Function ctor = rt.global().getPropertyAsFunction(rt, "Error");
  try {
    if (err.name == "TypeError" || err.name == "RangeError" || err.name == "SyntaxError" ||
        err.name == "ReferenceError" || err.name == "URIError" || err.name == "EvalError") {
      auto maybeCtor = rt.global().getProperty(rt, err.name.c_str());
      if (maybeCtor.isObject() && maybeCtor.asObject(rt).isFunction(rt)) {
        ctor = maybeCtor.asObject(rt).asFunction(rt);
      }
    }
  } catch (...) {
  }
  auto obj = ctor.callAsConstructor(rt, facebook::jsi::String::createFromUtf8(rt, err.message)).asObject(rt);
  obj.setProperty(rt, "name", facebook::jsi::String::createFromUtf8(rt, err.name));
  if (!err.stack.empty()) {
    obj.setProperty(rt, "stack", facebook::jsi::String::createFromUtf8(rt, err.stack));
  }
  return obj;
}

inline void throwCapturedJSError(facebook::jsi::Runtime &rt, const CapturedJSError &err) {
  throw facebook::jsi::JSError(rt, makeJSErrorObject(rt, err));
}

struct CallResult {
  std::shared_ptr<Frame> value;
  CapturedJSError error;
};

/// A managed WorkletRuntime backed by:
/// - RuntimeLifecycleMachine (P1)
/// - GuardedRuntime with RuntimeOwnershipCoordinator (P2 & P8)
/// - Per-runtime RuntimeMaterializationCache (P4 & P5)
/// - FIFO job queue with dedicated worker thread
class ManagedWorkletRuntime : public std::enable_shared_from_this<ManagedWorkletRuntime> {
 public:
  using RuntimeFactory = std::function<std::unique_ptr<facebook::jsi::Runtime>()>;

  ManagedWorkletRuntime(
      std::string name,
      RuntimeVariant variant,
      RuntimeFactory factory,
      RuntimeOwnershipCoordinator &coord)
      : name_(std::move(name)),
        lifecycle_(variant),
        coord_(coord),
        ownershipId_(coord.registerRuntime()),
        factory_(std::move(factory)) {
    // Eagerly construct the underlying runtime so runSync / runNative can use it immediately.
    auto raw = factory_();
    guardedRuntime_ = std::make_unique<GuardedRuntime>(std::move(raw), coord_, ownershipId_);
  }

  ~ManagedWorkletRuntime() {
    destroy();
  }

  const std::string &name() const noexcept { return name_; }
  OwnershipRuntimeId ownershipId() const noexcept { return ownershipId_; }
  bool isAlive() const { return lifecycle_.isAlive(); }

  /// Hand out ONLY the GuardedRuntime (P2: never a raw jsi::Runtime&).
  GuardedRuntime &guardedRuntime() {
    if (!guardedRuntime_) {
      throw std::runtime_error("[worklets] Runtime has been destroyed");
    }
    return *guardedRuntime_;
  }

  /// Schedule an arbitrary job on this runtime's FIFO queue.
  /// Returns false if the runtime is Stopping or Destroyed.
  bool scheduleJob(std::function<void(facebook::jsi::Runtime &, RuntimeMaterializationCache &)> job) {
    bool shouldStart = false;
    {
      std::lock_guard<std::mutex> lock(queueMu_);
      auto tr = lifecycle_.apply(LifecycleEvent::Schedule);
      if (!tr.accepted) {
        return false;
      }
      queue_.push_back(std::move(job));
      shouldStart = tr.shouldStartThread;
      if (shouldStart) {
        auto self = shared_from_this();
        workerThread_ = std::thread([self]() { self->workerLoop(); });
      }
    }
    queueCv_.notify_one();
    return true;
  }

  /// Execute a synchronous call:
  /// 1. Acquire GuardedRuntime (blocking if worker/native holds it, or detecting deadlock).
  /// 2. Drain any pending FIFO jobs first so sync sees prior async effects.
  /// 3. Compile/run code(captures, ...args) and encode the return Frame.
  CallResult runSync(
      uint64_t codeHash,
      const std::string &code,
      const std::shared_ptr<Frame> &captures,
      const std::vector<std::shared_ptr<Frame>> &args) {
    if (!lifecycle_.isAlive()) {
      CallResult res;
      res.error.hasError = true;
      res.error.name = "Error";
      res.error.message = "[worklets] Cannot run on a destroyed runtime";
      return res;
    }

    ScopedGuardedRuntimeAccess guard(*guardedRuntime_);
    if (!lifecycle_.isAlive()) {
      CallResult res;
      res.error.hasError = true;
      res.error.name = "Error";
      res.error.message = "[worklets] Cannot run on a destroyed runtime";
      return res;
    }

    drainQueuedJobsWhileOwning();
    return invokeCompiled(*guardedRuntime_, *guardedRuntime_->materializationCache(), codeHash, code, captures, args);
  }

  /// Run native code on the runtime's home thread with the guarded runtime reference (P2).
  bool runNative(std::function<void(facebook::jsi::Runtime &)> fn) {
    return scheduleJob([fn = std::move(fn)](facebook::jsi::Runtime &rt, RuntimeMaterializationCache &) {
      fn(rt);
    });
  }

  void setBeforeDestroyCallback(std::function<void(facebook::jsi::Runtime &)> cb) {
    beforeDestroyCb_ = std::move(cb);
  }

  /// Non-blocking abort (for abortWorkletRuntime): drops queued jobs, transitions
  /// Running -> Stopping, lets the currently running job finish, then worker exits cleanly.
  bool requestAbort() {
    std::deque<std::function<void(facebook::jsi::Runtime &, RuntimeMaterializationCache &)>> dropped;
    bool destroyNow = false;
    {
      std::lock_guard<std::mutex> lock(queueMu_);
      auto tr = lifecycle_.apply(LifecycleEvent::AbortOrTeardown);
      if (!tr.accepted) {
        return false;
      }
      dropped.swap(queue_);
      destroyNow = tr.shouldDestroyNow;
      if (!destroyNow && workerThread_.joinable()) {
        // Worker thread will finish its active job, destroy JS runtime, and exit cleanly.
        workerThread_.detach();
      }
    }
    queueCv_.notify_all();
    dropped.clear();
    if (destroyNow) {
      destroyRuntimeObjects();
    }
    return true;
  }

  /// Tear down the runtime, join the worker thread if started, and destroy the JS runtime.
  void destroy() {
    std::thread toJoin;
    bool destroyNow = false;
    std::deque<std::function<void(facebook::jsi::Runtime &, RuntimeMaterializationCache &)>> dropped;
    {
      std::lock_guard<std::mutex> lock(queueMu_);
      auto tr = lifecycle_.apply(LifecycleEvent::AbortOrTeardown);
      if (!tr.accepted) {
        // Already stopping or destroyed; if thread is joinable and not current thread, join it.
        if (workerThread_.joinable() && workerThread_.get_id() != std::this_thread::get_id()) {
          toJoin = std::move(workerThread_);
        }
      } else {
        dropped.swap(queue_);
        destroyNow = tr.shouldDestroyNow;
        if (workerThread_.joinable() && workerThread_.get_id() != std::this_thread::get_id()) {
          toJoin = std::move(workerThread_);
        }
      }
    }
    queueCv_.notify_all();
    // Drop cancelled jobs outside the lock (P8).
    dropped.clear();

    if (toJoin.joinable()) {
      toJoin.join();
    }

    if (destroyNow) {
      destroyRuntimeObjects();
    }
  }

  static CallResult invokeCompiled(
      facebook::jsi::Runtime &rt,
      RuntimeMaterializationCache &cache,
      uint64_t codeHash,
      const std::string &code,
      const std::shared_ptr<Frame> &captures,
      const std::vector<std::shared_ptr<Frame>> &args) {
    CallResult res;
    try {
      auto fn = compileOrGetWorkletCode(rt, cache, codeHash, code);
      detail::DecodedBufferTable sharedDecodedBuffers;
      std::vector<facebook::jsi::Value> jsArgs;
      jsArgs.reserve(args.size() + 1);
      jsArgs.push_back(captures ? decodeFrame(rt, std::static_pointer_cast<const Frame>(captures), cache, &sharedDecodedBuffers) : facebook::jsi::Value::undefined());
      for (const auto &a : args) {
        jsArgs.push_back(a ? decodeFrame(rt, std::static_pointer_cast<const Frame>(a), cache, &sharedDecodedBuffers) : facebook::jsi::Value::undefined());
      }
      auto ret = fn.call(rt, static_cast<const facebook::jsi::Value *>(jsArgs.data()), jsArgs.size());
      res.value = encodeFrame(rt, ret);
    } catch (const facebook::jsi::JSError &e) {
      res.error = captureJSError(rt, e);
    } catch (const std::exception &e) {
      res.error.hasError = true;
      res.error.name = "Error";
      res.error.message = e.what();
    }
    return res;
  }

 private:
  void drainQueuedJobsWhileOwning() {
    size_t remaining = 0;
    {
      std::lock_guard<std::mutex> lock(queueMu_);
      remaining = queue_.size();
    }
    while (remaining-- > 0) {
      std::function<void(facebook::jsi::Runtime &, RuntimeMaterializationCache &)> job;
      {
        std::lock_guard<std::mutex> lock(queueMu_);
        if (queue_.empty() || !lifecycle_.isAlive()) {
          return;
        }
        job = std::move(queue_.front());
        queue_.pop_front();
      }
      if (job) {
        try {
          job(*guardedRuntime_, *guardedRuntime_->materializationCache());
        } catch (...) {
        }
      }
    }
  }

  void workerLoop() {
    while (true) {
      std::function<void(facebook::jsi::Runtime &, RuntimeMaterializationCache &)> job;
      {
        std::unique_lock<std::mutex> lock(queueMu_);
        queueCv_.wait(lock, [&]() {
          return !queue_.empty() || lifecycle_.state() == LifecycleState::Stopping;
        });
        if (lifecycle_.state() == LifecycleState::Stopping) {
          break;
        }
        if (queue_.empty()) {
          continue;
        }
        job = std::move(queue_.front());
        queue_.pop_front();
      }

      if (job) {
        try {
          ScopedGuardedRuntimeAccess guard(*guardedRuntime_);
          if (lifecycle_.isAlive()) {
            job(*guardedRuntime_, *guardedRuntime_->materializationCache());
          }
        } catch (...) {
        }
      }
    }

    // Worker exits: destroy JS objects first, then mark WorkerStop -> Destroyed.
    destroyRuntimeObjects();
    {
      std::lock_guard<std::mutex> lock(queueMu_);
      if (lifecycle_.state() == LifecycleState::Stopping) {
        lifecycle_.apply(LifecycleEvent::WorkerStop);
      }
    }
  }

  void destroyRuntimeObjects() {
    std::lock_guard<std::mutex> lock(destroyMu_);
    if (!guardedRuntime_) return;
    // Clear weak caches while holding ownership, before destroying the underlying runtime.
    {
      ScopedGuardedRuntimeAccess guard(*guardedRuntime_);
      if (beforeDestroyCb_) {
        beforeDestroyCb_(*guardedRuntime_);
      }
      guardedRuntime_->materializationCache()->clear();
    }
    guardedRuntime_->destroyUnderlying();
    guardedRuntime_.reset();
  }

  std::string name_;
  RuntimeLifecycleMachine lifecycle_;
  RuntimeOwnershipCoordinator &coord_;
  OwnershipRuntimeId ownershipId_;
  RuntimeFactory factory_;

  std::mutex destroyMu_;
  std::function<void(facebook::jsi::Runtime &)> beforeDestroyCb_;
  std::unique_ptr<GuardedRuntime> guardedRuntime_;

  std::mutex queueMu_;
  std::condition_variable queueCv_;
  std::deque<std::function<void(facebook::jsi::Runtime &, RuntimeMaterializationCache &)>> queue_;
  std::thread workerThread_;
};

} // namespace worklets
