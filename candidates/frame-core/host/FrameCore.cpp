// bench::Core v2 adapter for frame-core (desktop Hermes/JSI harness).
#include <bench/Core.h>
#include <worklets/Compat/StableApi.h>
#include <worklets/Core/Frame.h>
#include <worklets/Core/GuardedRuntime.h>
#include <worklets/Core/WorkletRuntimeEngine.h>
#include <worklets/StateMachines/AsyncCallMachine.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace jsi = facebook::jsi;
using namespace worklets;

namespace bench {
namespace {

struct PendingPromise {
  std::shared_ptr<jsi::Function> resolve;
  std::shared_ptr<jsi::Function> reject;
};

class FrameCore final : public Core {
 public:
  std::string name() const override {
    return "frame-core";
  }

  void install(jsi::Runtime &main, const HostServices &host) override {
    host_ = host;
    mainAlive_.store(true, std::memory_order_release);

    auto core = jsi::Object(main);

    core.setProperty(
        main,
        "createRuntime",
        jsi::Function::createFromHostFunction(
            main,
            jsi::PropNameID::forAscii(main, "createRuntime"),
            1,
            [this](jsi::Runtime &rt, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
              std::string rname = (count > 0 && args[0].isString()) ? args[0].asString(rt).utf8(rt) : "worker";
              int id = createManagedRuntime(rname, RuntimeVariant::Worker);
              return jsi::Value(id);
            }));

    core.setProperty(
        main,
        "uiRuntime",
        jsi::Function::createFromHostFunction(
            main,
            jsi::PropNameID::forAscii(main, "uiRuntime"),
            0,
            [this](jsi::Runtime &, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
              return jsi::Value(getOrCreateUIRuntime());
            }));

    core.setProperty(
        main,
        "destroyRuntime",
        jsi::Function::createFromHostFunction(
            main,
            jsi::PropNameID::forAscii(main, "destroyRuntime"),
            1,
            [this](jsi::Runtime &, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
              if (count < 1 || !args[0].isNumber()) return jsi::Value::undefined();
              int id = static_cast<int>(args[0].asNumber());
              std::shared_ptr<ManagedWorkletRuntime> target;
              {
                std::lock_guard<std::mutex> lock(mu_);
                if (id == uiRuntimeId_) return jsi::Value::undefined();
                auto it = runtimes_.find(id);
                if (it != runtimes_.end()) {
                  target = std::move(it->second);
                  runtimes_.erase(it);
                }
              }
              if (target) {
                target->destroy();
              }
              return jsi::Value::undefined();
            }));

    core.setProperty(
        main,
        "makeWorklet",
        jsi::Function::createFromHostFunction(
            main,
            jsi::PropNameID::forAscii(main, "makeWorklet"),
            2,
            [](jsi::Runtime &rt, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
              if (count < 1 || !args[0].isString()) {
                throw jsi::JSError(rt, "makeWorklet expects (code, captures)");
              }
              auto rec = std::make_shared<WorkletRecord>();
              rec->id = nextWorkletId();
              rec->code = args[0].asString(rt).utf8(rt);
              rec->codeHash = hashString64(rec->code);
              rec->captures = (count >= 2) ? encodeFrame(rt, args[1]) : Frame::makeUndefined();

              size_t extBytes = sizeof(WorkletRecord) + rec->code.capacity() +
                  (rec->captures ? rec->captures->byteSize() : 0);
              auto obj = jsi::Object(rt);
              obj.setNativeState(rt, std::make_shared<WorkletBrand>(std::move(rec)));
              obj.setExternalMemoryPressure(rt, extBytes);
              return obj;
            }));

    core.setProperty(
        main,
        "makeSharedNumber",
        jsi::Function::createFromHostFunction(
            main,
            jsi::PropNameID::forAscii(main, "makeSharedNumber"),
            1,
            [](jsi::Runtime &rt, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
              double init = (count > 0 && args[0].isNumber()) ? args[0].asNumber() : 0.0;
              auto cell = std::make_shared<SharedNumberCell>(init);
              return jsi::Object::createFromHostObject(rt, std::make_shared<SharedNumberHostObject>(std::move(cell)));
            }));

    core.setProperty(
        main,
        "runSync",
        jsi::Function::createFromHostFunction(
            main,
            jsi::PropNameID::forAscii(main, "runSync"),
            3,
            [this](jsi::Runtime &rt, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
              if (count < 2 || !args[0].isNumber() || !args[1].isString()) {
                throw jsi::JSError(rt, "runSync expects (id, code, captures, ...args)");
              }
              int id = static_cast<int>(args[0].asNumber());
              auto target = findRuntime(id);
              if (!target || !target->isAlive()) {
                throw jsi::JSError(rt, "[worklets] Runtime does not exist or was destroyed");
              }

              std::string code = args[1].asString(rt).utf8(rt);
              uint64_t codeHash = hashString64(code);
              detail::BufferDedupTable sharedBuffers;
              auto captures = (count >= 3) ? encodeFrame(rt, args[2], &sharedBuffers) : Frame::makeUndefined();
              std::vector<std::shared_ptr<Frame>> callArgs;
              if (count > 3) {
                callArgs.reserve(count - 3);
                for (size_t i = 3; i < count; ++i) {
                  callArgs.push_back(encodeFrame(rt, args[i], &sharedBuffers));
                }
              }

              auto res = target->runSync(codeHash, code, captures, callArgs);
              if (res.error.hasError) {
                throwCapturedJSError(rt, res.error);
              }
              return res.value ? decodeFrame(rt, std::static_pointer_cast<const Frame>(res.value), mainCache_) : jsi::Value::undefined();
            }));

    core.setProperty(
        main,
        "runAsync",
        jsi::Function::createFromHostFunction(
            main,
            jsi::PropNameID::forAscii(main, "runAsync"),
            3,
            [this](jsi::Runtime &rt, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
              if (count < 2 || !args[0].isNumber() || !args[1].isString()) {
                throw jsi::JSError(rt, "runAsync expects (id, code, captures, ...args)");
              }
              int id = static_cast<int>(args[0].asNumber());
              std::string code = args[1].asString(rt).utf8(rt);
              uint64_t codeHash = hashString64(code);

              std::shared_ptr<Frame> captures;
              std::vector<std::shared_ptr<Frame>> callArgs;
              CapturedJSError encodeErr;
              try {
                detail::BufferDedupTable sharedBuffers;
                captures = (count >= 3) ? encodeFrame(rt, args[2], &sharedBuffers) : Frame::makeUndefined();
                if (count > 3) {
                  callArgs.reserve(count - 3);
                  for (size_t i = 3; i < count; ++i) {
                    callArgs.push_back(encodeFrame(rt, args[i], &sharedBuffers));
                  }
                }
              } catch (const jsi::JSError &e) {
                encodeErr = captureJSError(rt, e);
              }

              auto target = findRuntime(id);
              auto promiseCtor = rt.global().getPropertyAsFunction(rt, "Promise");

              auto pending = std::make_shared<PendingPromise>();
              auto executor = jsi::Function::createFromHostFunction(
                  rt,
                  jsi::PropNameID::forAscii(rt, "executor"),
                  2,
                  [pending](jsi::Runtime &r, const jsi::Value &, const jsi::Value *pargs, size_t pcount) -> jsi::Value {
                    if (pcount >= 2 && pargs[0].isObject() && pargs[1].isObject()) {
                      pending->resolve = std::make_shared<jsi::Function>(pargs[0].asObject(r).asFunction(r));
                      pending->reject = std::make_shared<jsi::Function>(pargs[1].asObject(r).asFunction(r));
                    }
                    return jsi::Value::undefined();
                  });
              auto promise = promiseCtor.callAsConstructor(rt, executor);

              if (encodeErr.hasError) {
                if (pending->reject) {
                  pending->reject->call(rt, makeJSErrorObject(rt, encodeErr));
                }
                pending->resolve.reset();
                pending->reject.reset();
                return promise;
              }

              if (!target || !target->isAlive()) {
                CapturedJSError deadErr;
                deadErr.hasError = true;
                deadErr.name = "Error";
                deadErr.message = "[worklets] Runtime does not exist or was destroyed";
                if (pending->reject) {
                  pending->reject->call(rt, makeJSErrorObject(rt, deadErr));
                }
                pending->resolve.reset();
                pending->reject.reset();
                return promise;
              }

              auto machine = std::make_shared<AsyncCallMachine>();
              liveHandles_.fetch_add(1, std::memory_order_relaxed);
              auto postToMain = host_.postToMain;

              bool scheduled = target->scheduleJob(
                  [this, machine, pending, postToMain, codeHash, code = std::move(code),
                   captures = std::move(captures), callArgs = std::move(callArgs)](
                      jsi::Runtime &workerRt, RuntimeMaterializationCache &workerCache) {
                    if (!machine->apply(AsyncCallEvent::StartRun).accepted) {
                      return;
                    }
                    auto res = ManagedWorkletRuntime::invokeCompiled(
                        workerRt, workerCache, codeHash, code, captures, callArgs);
                    bool callerOk = mainAlive_.load(std::memory_order_acquire);
                    auto fin = machine->apply(AsyncCallEvent::FinishRun, callerOk);
                    if (fin.shouldPostSettle) {
                      postToMain([this, machine, pending, res = std::move(res)](jsi::Runtime &mainRt) {
                        bool alive = mainAlive_.load(std::memory_order_acquire);
                        auto st = machine->apply(AsyncCallEvent::SettleOnCaller, alive);
                        if (st.shouldExecuteSettle) {
                          if (res.error.hasError) {
                            if (pending->reject) {
                              pending->reject->call(mainRt, makeJSErrorObject(mainRt, res.error));
                            }
                          } else {
                            if (pending->resolve) {
                              auto val = res.value ? decodeFrame(mainRt, std::static_pointer_cast<const Frame>(res.value), mainCache_)
                                                   : jsi::Value::undefined();
                              pending->resolve->call(mainRt, val);
                            }
                          }
                        }
                        if (st.shouldReleasePromise) {
                          pending->resolve.reset();
                          pending->reject.reset();
                          liveHandles_.fetch_sub(1, std::memory_order_relaxed);
                        }
                      });
                    } else if (fin.shouldReleasePromise) {
                      liveHandles_.fetch_sub(1, std::memory_order_relaxed);
                    }
                  });

              if (!scheduled) {
                CapturedJSError deadErr;
                deadErr.hasError = true;
                deadErr.name = "Error";
                deadErr.message = "[worklets] Runtime was destroyed before job could be scheduled";
                if (pending->reject) {
                  pending->reject->call(rt, makeJSErrorObject(rt, deadErr));
                }
                pending->resolve.reset();
                pending->reject.reset();
                liveHandles_.fetch_sub(1, std::memory_order_relaxed);
              }

              return promise;
            }));

    core.setProperty(
        main,
        "stats",
        jsi::Function::createFromHostFunction(
            main,
            jsi::PropNameID::forAscii(main, "stats"),
            0,
            [this](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
              auto obj = jsi::Object(r);
              obj.setProperty(r, "liveHandles", static_cast<double>(liveHandles_.load(std::memory_order_relaxed)));
              return obj;
            }));

    (void)worklets::Serializable::undefined();
    main.global().setProperty(main, "__core", core);
  }

  std::map<std::string, double> stats() override {
    return {{"liveHandles", static_cast<double>(liveHandles_.load(std::memory_order_relaxed))}};
  }

  bool runNative(int id, std::function<void(jsi::Runtime &)> fn) override {
    auto target = findRuntime(id);
    if (!target) return false;
    return target->runNative(std::move(fn));
  }

  void shutdown() override {
    mainAlive_.store(false, std::memory_order_release);
    std::vector<std::shared_ptr<ManagedWorkletRuntime>> toDestroy;
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto &kv : runtimes_) {
        toDestroy.push_back(std::move(kv.second));
      }
      runtimes_.clear();
      uiRuntimeId_ = 0;
    }
    for (auto &rt : toDestroy) {
      if (rt) rt->destroy();
    }
    mainCache_.clear();
  }

 private:
  int createManagedRuntime(const std::string &rname, RuntimeVariant variant) {
    auto factory = [host = host_, rname]() -> std::unique_ptr<jsi::Runtime> {
      if (host.makeRuntimeWith) {
        RuntimeOptions opts;
        opts.name = rname;
        // P4: always compile eagerly so Hermes doesn't retain ~166 KB lazy compiler state per worklet.
        opts.compile = CompileMode::Eager;
        return host.makeRuntimeWith(opts);
      }
      return host.makeRuntime();
    };
    auto rt = std::make_shared<ManagedWorkletRuntime>(rname, variant, std::move(factory), coord_);
    std::lock_guard<std::mutex> lock(mu_);
    int id = nextRuntimeId_++;
    runtimes_.emplace(id, std::move(rt));
    return id;
  }

  int getOrCreateUIRuntime() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (uiRuntimeId_ != 0) return uiRuntimeId_;
    }
    int id = createManagedRuntime("ui", RuntimeVariant::Worker);
    std::lock_guard<std::mutex> lock(mu_);
    if (uiRuntimeId_ == 0) {
      uiRuntimeId_ = id;
      return id;
    }
    return uiRuntimeId_;
  }

  std::shared_ptr<ManagedWorkletRuntime> findRuntime(int id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = runtimes_.find(id);
    if (it == runtimes_.end()) return nullptr;
    return it->second;
  }

  HostServices host_;
  RuntimeOwnershipCoordinator coord_;
  RuntimeMaterializationCache mainCache_;
  std::atomic<bool> mainAlive_{false};
  std::atomic<int64_t> liveHandles_{0};

  std::mutex mu_;
  int nextRuntimeId_ = 1;
  int uiRuntimeId_ = 0;
  std::unordered_map<int, std::shared_ptr<ManagedWorkletRuntime>> runtimes_;
};

} // namespace

std::unique_ptr<Core> createCore() {
  return std::make_unique<FrameCore>();
}

} // namespace bench
