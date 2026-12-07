#include <worklets/Core/EngineInternal.h>

namespace worklets {

namespace {

Mutex gEngineMu;
std::shared_ptr<FrameCoreEngine> gCurrentEngine FC_GUARDED_BY(gEngineMu);

Mutex gReloadStashMu;
std::vector<std::shared_ptr<Serializable>> gReloadStash FC_GUARDED_BY(gReloadStashMu);
std::vector<std::weak_ptr<Serializable>> gReloadTakenWeak FC_GUARDED_BY(gReloadStashMu);

} // namespace

// --- FrameCoreEngine implementation ------------------------------------------

std::shared_ptr<FrameCoreEngine> FrameCoreEngine::current() {
  MutexLock lock(gEngineMu);
  return gCurrentEngine;
}

void FrameCoreEngine::setCurrent(std::shared_ptr<FrameCoreEngine> engine) {
  MutexLock lock(gEngineMu);
  gCurrentEngine = std::move(engine);
}

FrameCoreEngine::FrameCoreEngine(jsi::Runtime &rnRuntime, PlatformHooks hooks)
    : rnRuntime_(rnRuntime), hooks_(std::move(hooks)) {}

FrameCoreEngine::~FrameCoreEngine() {
  shutdown();
}

void FrameCoreEngine::install() {
  rnThreadId_ = std::this_thread::get_id();
  // 1. Create UIScheduler and UIRunLoop
  uiScheduler_ = std::make_shared<UIScheduler>(hooks_.scheduleOnUIThread, hooks_.isOnUIThread);
  uiRunLoop_ = std::make_shared<UIRunLoop>(hooks_.scheduleOnUIThread, hooks_.schedulePlatformFrame);
  uiRunLoop_->setClockProviders(hooks_.performanceNowMs, hooks_.timerTimestampMs);
  auto makeConsoleForwarder = [weakSelf = weak_from_this()]() {
    return [weakSelf](jsi::Runtime &r, const std::string &level, const jsi::Value *args, size_t count) {
      auto s = weakSelf.lock();
      if (!s || !s->hooks_.scheduleOnRNThread) return;
      auto encoded = std::make_shared<std::vector<std::shared_ptr<Serializable>>>();
      encoded->reserve(count);
      for (size_t i = 0; i < count; ++i) {
        if (args[i].isObject()) {
          auto o = args[i].asObject(r);
          // In no-bundle mode, non-worklet functions / host functions log as {}
          if (o.isFunction(r) && !o.hasProperty(r, "__workletHash")) {
            encoded->push_back(std::make_shared<ObjectSerializable>(
                std::vector<std::pair<std::string, std::shared_ptr<Serializable>>>{}));
            continue;
          }
          // ShareableHost logs its own properties ({ isHost: true, __shareableRef: true, value })
          if (o.hasNativeState<ShareableHostBrand>(r)) {
            std::vector<std::pair<std::string, std::shared_ptr<Serializable>>> props;
            props.emplace_back("isHost", std::make_shared<PrimitiveSerializable>(Serializable::ValueType::BooleanType, 0.0, true));
            props.emplace_back("__shareableRef", std::make_shared<PrimitiveSerializable>(Serializable::ValueType::BooleanType, 0.0, true));
            props.emplace_back("value", s->encodeSerializable(r, o.getProperty(r, "value")));
            encoded->push_back(std::make_shared<ObjectSerializable>(std::move(props)));
            continue;
          }
        }
        // Let Promise / circularReference errors throw on the UI thread as expected
        encoded->push_back(s->encodeSerializable(r, args[i]));
      }
      s->hooks_.scheduleOnRNThread([level, encoded](jsi::Runtime &rnRt) {
        try {
          auto cVal = rnRt.global().getProperty(rnRt, "console");
          if (!cVal.isObject()) return;
          auto cObj = cVal.asObject(rnRt);
          auto fnVal = cObj.getProperty(rnRt, level.c_str());
          if (!fnVal.isObject() || !fnVal.asObject(rnRt).isFunction(rnRt)) return;
          std::vector<jsi::Value> rnArgs;
          rnArgs.reserve(encoded->size());
          for (const auto &ser : *encoded) {
            rnArgs.push_back(ser ? ser->toJSValue(rnRt) : jsi::Value::undefined());
          }
          fnVal.asObject(rnRt).asFunction(rnRt).callWithThis(
              rnRt, cObj, static_cast<const jsi::Value *>(rnArgs.data()), rnArgs.size());
        } catch (...) {
        }
      });
    };
  };

  if (hooks_.consoleLog) {
    uiRunLoop_->setConsoleHandler(hooks_.consoleLog);
  }
  uiRunLoop_->setConsoleForwarder(makeConsoleForwarder());
  uiRunLoop_->setErrorReporter([weakSelf = weak_from_this()](jsi::Runtime &rt, const jsi::JSError &e) {
    auto s = weakSelf.lock();
    if (!s || !s->hooks_.scheduleOnRNThread) return;
    auto err = captureJSError(rt, e);
    s->hooks_.scheduleOnRNThread([err = std::move(err)](jsi::Runtime &rnRt) {
      try {
        auto eu = rnRt.global().getProperty(rnRt, "ErrorUtils");
        if (eu.isObject()) {
          auto report = eu.asObject(rnRt).getProperty(rnRt, "reportFatalError");
          if (report.isObject() && report.asObject(rnRt).isFunction(rnRt)) {
            report.asObject(rnRt).asFunction(rnRt).call(rnRt, makeJSErrorObject(rnRt, err));
          }
        }
      } catch (...) {
      }
    });
  });

  // 2. Create UI runtime (GuardedRuntime backed by eager Hermes runtime, P2 & P4)
  auto uiFactory = [createFn = hooks_.createHermesRuntime]() -> std::unique_ptr<jsi::Runtime> {
    return createFn("UI");
  };
  auto managedUI = std::make_shared<ManagedWorkletRuntime>("UI", RuntimeVariant::UI, std::move(uiFactory), coord_);
  managedUI->setBeforeDestroyCallback([](jsi::Runtime &grt) {
    RuntimePointerRegistry::shared().unregisterRuntime(&grt);
    clearPerRuntimeCaches(grt);
  });
  uiRuntime_ = std::make_shared<WorkletRuntime>(2, "UI", managedUI, uiRunLoop_);

  // Register guarded pointer so StableApi::getWeakRuntimeFromJSIRuntime works
  RuntimePointerRegistry::shared().registerRuntime(&uiRuntime_->guardedRuntime(), uiRuntime_);

  // 3. Install UI runtime globals BEFORE any job runs (bug family 5 in docs/DESIGN.md; docs/INTERFACE.md §3)
  {
    auto &uiRt = uiRuntime_->guardedRuntime();
    uiRt.global().setProperty(uiRt, "global", uiRt.global());
    uiRt.global().setProperty(uiRt, "__RUNTIME_KIND", jsi::Value(2));
    uiRt.global().setProperty(uiRt, "__RUNTIME_ID", jsi::Value(2));
    uiRt.global().setProperty(uiRt, "__RUNTIME_NAME", jsi::String::createFromAscii(uiRt, "UI"));
    uiRt.global().setProperty(uiRt, "_WORKLET", jsi::Value(true));
    uiRunLoop_->installGlobals(uiRt, /*isUI=*/true);
    installProxyOnRuntime(uiRt, /*runtimeKind=*/2, /*runtimeId=*/2);
  }

  // 4. Install RN runtime globals & __frameCore
  rnRuntime_.global().setProperty(rnRuntime_, "__RUNTIME_KIND", jsi::Value(1));
  rnRuntime_.global().setProperty(rnRuntime_, "__RUNTIME_ID", jsi::Value(1));
  rnRuntime_.global().setProperty(rnRuntime_, "__RUNTIME_NAME", jsi::String::createFromAscii(rnRuntime_, "RN"));
  rnRuntime_.global().setProperty(rnRuntime_, "_WORKLET", jsi::Value(false));
  installProxyOnRuntime(rnRuntime_, /*runtimeKind=*/1, /*runtimeId=*/1);
}

void FrameCoreEngine::shutdown() {
  bool wasAlive = rnAlive_.exchange(false, std::memory_order_acq_rel);
  remoteFnReleaseQueue_.close();

  if (wasAlive && std::this_thread::get_id() == rnThreadId_) {
    BabelWorkletSerializable::clearCacheForRuntime(rnRuntime_);
  }

  if (uiRunLoop_) {
    uiRunLoop_->halt();
  }

  std::vector<std::shared_ptr<WorkletRuntime>> workers;
  {
    MutexLock lock(runtimesMu_);
    for (auto &kv : workerRuntimes_) {
      if (auto w = kv.second.lock()) {
        workers.push_back(std::move(w));
      }
    }
    workerRuntimes_.clear();
  }

  for (auto &w : workers) {
    if (w && w->managed()) {
      RuntimePointerRegistry::shared().unregisterRuntime(&w->guardedRuntime());
      BabelWorkletSerializable::clearCacheForRuntime(w->guardedRuntime());
      w->managed()->destroy();
    }
  }

  if (uiRuntime_ && uiRuntime_->managed()) {
    RuntimePointerRegistry::shared().unregisterRuntime(&uiRuntime_->guardedRuntime());
    BabelWorkletSerializable::clearCacheForRuntime(uiRuntime_->guardedRuntime());
    uiRuntime_->managed()->destroy();
    uiRuntime_.reset();
  }

  {
    MutexLock lock(remoteFnMu_);
    remoteFunctions_.clear();
  }
}

std::shared_ptr<WorkletRuntime> FrameCoreEngine::uiRuntime() const {
  return uiRuntime_;
}

std::shared_ptr<UIScheduler> FrameCoreEngine::uiScheduler() const {
  return uiScheduler_;
}

std::shared_ptr<UIRunLoop> FrameCoreEngine::uiRunLoop() const {
  return uiRunLoop_;
}

std::shared_ptr<WorkletRuntime> FrameCoreEngine::findRuntimeById(int32_t id) const {
  if (id == 2) return uiRuntime_;
  MutexLock lock(runtimesMu_);
  auto it = workerRuntimes_.find(id);
  return it == workerRuntimes_.end() ? nullptr : it->second.lock();
}


void FrameCoreEngine::reportErrorToRN(jsi::Runtime &rt, const jsi::JSError &e) {
  if (!hooks_.scheduleOnRNThread) return;
  auto err = captureJSError(rt, e);
  err.stack = formatRemoteStack(rt, err.stack);
  hooks_.scheduleOnRNThread([err = std::move(err)](jsi::Runtime &rnRt) {
    try {
      auto errObj = makeJSErrorObject(rnRt, err);
      auto custom = rnRt.global().getProperty(rnRt, "__reportFatalRemoteError");
      if (custom.isObject() && custom.asObject(rnRt).isFunction(rnRt)) {
        custom.asObject(rnRt).asFunction(rnRt).call(rnRt, errObj, jsi::Value(true));
        return;
      }
      auto eu = rnRt.global().getProperty(rnRt, "ErrorUtils");
      if (eu.isObject()) {
        auto report = eu.asObject(rnRt).getProperty(rnRt, "reportFatalError");
        if (report.isObject() && report.asObject(rnRt).isFunction(rnRt)) {
          report.asObject(rnRt).asFunction(rnRt).call(rnRt, errObj);
        }
      }
    } catch (...) {
    }
  });
}

jsi::Value FrameCoreEngine::runSyncWorklet(
    const std::shared_ptr<WorkletRuntime> &target,
    const std::shared_ptr<Serializable> &worklet,
    const jsi::Value *args,
    size_t argCount) {
  if (!target || !target->managed() || !target->managed()->isAlive()) {
    throw std::runtime_error("[worklets] Target runtime is not alive");
  }
  auto &rt = target->guardedRuntime();
  ScopedGuardedRuntimeAccess guard(rt);
  try {
    auto fnVal = worklet->toJSValue(rt);
    if (!fnVal.isObject() || !fnVal.asObject(rt).isFunction(rt)) {
      throw jsi::JSError(rt, "[worklets] Serializable did not evaluate to a function");
    }
    auto ret = fnVal.asObject(rt).asFunction(rt).call(rt, args, argCount);
    if (target->runLoop()) {
      target->runLoop()->drainMicrotasks(rt);
    }
    return ret;
  } catch (const jsi::JSError &e) {
    reportErrorToRN(rt, e);
    return jsi::Value::undefined();
  }
}

jsi::Value FrameCoreEngine::runSyncFunction(
    const std::shared_ptr<WorkletRuntime> &target,
    const jsi::Function &worklet,
    const jsi::Value *args,
    size_t argCount) {
  if (!target || !target->managed() || !target->managed()->isAlive()) {
    throw std::runtime_error("[worklets] Target runtime is not alive");
  }
  auto &rt = target->guardedRuntime();
  ScopedGuardedRuntimeAccess guard(rt);
  try {
    auto ret = worklet.call(rt, args, argCount);
    if (target->runLoop()) {
      target->runLoop()->drainMicrotasks(rt);
    }
    return ret;
  } catch (const jsi::JSError &e) {
    reportErrorToRN(rt, e);
    return jsi::Value::undefined();
  }
}

void FrameCoreEngine::installRequestAnimationFrame(
    jsi::Runtime &,
    const RequestAnimationFrameHostFunction &rafFn) {
  if (uiRunLoop_) {
    uiRunLoop_->installExternalRAF(rafFn);
  }
}

void FrameCoreEngine::installProxyOnRuntime(jsi::Runtime &rt, int32_t /*runtimeKind*/, int32_t /*runtimeId*/) {
  auto weakSelf = weak_from_this();
  auto proxy = jsi::Object(rt);

  auto setFn = [&](const char *name, unsigned int paramCount, jsi::HostFunctionType fn) {
    proxy.setProperty(
        rt, name, jsi::Function::createFromHostFunction(rt, jsi::PropNameID::forAscii(rt, name), paramCount, std::move(fn)));
  };

  setFn("createSerializable", 2, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    bool persistRemote = (count >= 2 && args[1].isBool() && args[1].getBool());
    auto ser = self->encodeSerializable(r, argAt(args, count, 0), 0, persistRemote);
    return self->wrapSerializableRef(r, std::move(ser));
  });

  setFn("isSerializableRef", 1, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    if (count < 1 || !args[0].isObject()) return jsi::Value(false);
    auto obj = args[0].asObject(r);
    return jsi::Value(obj.hasNativeState<SerializableBrand>(r) || obj.hasNativeState<SynchronizableBrand>(r));
  });

  setFn("createSerializableWorklet", 2, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    auto ser = self->encodeSerializable(r, argAt(args, count, 0));
    return self->wrapSerializableRef(r, std::move(ser));
  });

  setFn("createSerializableRemoteFunction", 2, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    auto ser = self->encodeSerializable(r, argAt(args, count, 0));
    return self->wrapSerializableRef(r, std::move(ser));
  });

  setFn("createSerializableNonWorkletFunction", 2, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    auto ser = self->encodeSerializable(r, argAt(args, count, 0));
    return self->wrapSerializableRef(r, std::move(ser));
  });

  setFn("createSerializableHostObject", 1, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    auto ser = self->encodeSerializable(r, argAt(args, count, 0));
    return self->wrapSerializableRef(r, std::move(ser));
  });

  setFn("createSerializableError", 3, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    std::string name = (count > 0 && args[0].isString()) ? args[0].asString(r).utf8(r) : "Error";
    std::string msg = (count > 1 && args[1].isString()) ? args[1].asString(r).utf8(r) : "";
    std::string stk = (count > 2 && args[2].isString()) ? args[2].asString(r).utf8(r) : "";
    return self->wrapSerializableRef(r, std::make_shared<ErrorSerializable>(std::move(name), std::move(msg), std::move(stk)));
  });

  setFn("createSerializableRegExp", 2, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    std::string pat = (count > 0 && args[0].isString()) ? args[0].asString(r).utf8(r) : "";
    std::string fl = (count > 1 && args[1].isString()) ? args[1].asString(r).utf8(r) : "";
    return self->wrapSerializableRef(r, std::make_shared<RegExpSerializable>(std::move(pat), std::move(fl)));
  });

  setFn("createSerializableArrayBuffer", 1, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    auto ser = self->encodeSerializable(r, argAt(args, count, 0));
    return self->wrapSerializableRef(r, std::move(ser));
  });

  setFn("createSerializableMap", 2, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    std::vector<std::shared_ptr<Serializable>> keys, vals;
    if (count >= 2 && args[0].isObject() && args[1].isObject()) {
      auto ka = args[0].asObject(r).asArray(r);
      auto va = args[1].asObject(r).asArray(r);
      size_t n = ka.size(r);
      for (size_t i = 0; i < n; ++i) {
        keys.push_back(self->encodeSerializable(r, ka.getValueAtIndex(r, i)));
        vals.push_back(self->encodeSerializable(r, va.getValueAtIndex(r, i)));
      }
    }
    return self->wrapSerializableRef(r, std::make_shared<MapSerializable>(std::move(keys), std::move(vals)));
  });

  setFn("createSerializableSet", 1, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    std::vector<std::shared_ptr<Serializable>> vals;
    if (count >= 1 && args[0].isObject()) {
      auto va = args[0].asObject(r).asArray(r);
      size_t n = va.size(r);
      for (size_t i = 0; i < n; ++i) {
        vals.push_back(self->encodeSerializable(r, va.getValueAtIndex(r, i)));
      }
    }
    return self->wrapSerializableRef(r, std::make_shared<SetSerializable>(std::move(vals)));
  });

  // scheduleOnUI(serializableWorkletOrArray, serializableArgsOrArray?)
  setFn("scheduleOnUI", 3, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || !self->uiScheduler_ || !self->uiRuntime_ || count < 1) return jsi::Value::undefined();
    auto workletsSer = extractSerializable(r, args[0], "scheduleOnUI worklets");
    std::shared_ptr<Serializable> argsSer = (count >= 2 && !args[1].isUndefined())
        ? extractSerializable(r, args[1], "scheduleOnUI args")
        : nullptr;
    self->uiScheduler_->scheduleOnUI([weakSelf, workletsSer = std::move(workletsSer), argsSer = std::move(argsSer)]() {
      auto s = weakSelf.lock();
      if (!s || !s->uiRuntime_ || !s->uiRuntime_->managed()->isAlive()) return;
      auto &uiRt = s->uiRuntime_->guardedRuntime();
      ScopedGuardedRuntimeAccess guard(uiRt);
      try {
        auto wValRoot = workletsSer->toJSValue(uiRt);
        // Fast path: direct single worklet (no wrapper array allocations)
        if (wValRoot.isObject() && wValRoot.asObject(uiRt).isFunction(uiRt)) {
          auto fn = wValRoot.asObject(uiRt).asFunction(uiRt);
          if (!argsSer) {
            fn.call(uiRt);
          } else {
            auto aVal = argsSer->toJSValue(uiRt);
            std::vector<jsi::Value> callArgs;
            if (aVal.isObject() && aVal.asObject(uiRt).isArray(uiRt)) {
              auto aArr = aVal.asObject(uiRt).asArray(uiRt);
              size_t an = aArr.size(uiRt);
              callArgs.reserve(an);
              for (size_t j = 0; j < an; ++j) callArgs.push_back(aArr.getValueAtIndex(uiRt, j));
            }
            fn.call(uiRt, static_cast<const jsi::Value *>(callArgs.data()), callArgs.size());
          }
        } else if (wValRoot.isObject() && wValRoot.asObject(uiRt).isArray(uiRt)) {
          // Batch form: an array of worklets with a parallel array of argument arrays.
          auto wArr = wValRoot.asObject(uiRt).asArray(uiRt);
          auto aArrVal = argsSer ? argsSer->toJSValue(uiRt) : jsi::Value::undefined();
          size_t n = wArr.size(uiRt);
          for (size_t i = 0; i < n; ++i) {
            auto wVal = wArr.getValueAtIndex(uiRt, i);
            if (!wVal.isObject() || !wVal.asObject(uiRt).isFunction(uiRt)) continue;
            std::vector<jsi::Value> callArgs;
            if (aArrVal.isObject() && aArrVal.asObject(uiRt).isArray(uiRt)) {
              auto aOuter = aArrVal.asObject(uiRt).asArray(uiRt);
              if (i < aOuter.size(uiRt)) {
                auto aInnerVal = aOuter.getValueAtIndex(uiRt, i);
                if (aInnerVal.isObject() && aInnerVal.asObject(uiRt).isArray(uiRt)) {
                  auto aInner = aInnerVal.asObject(uiRt).asArray(uiRt);
                  for (size_t j = 0; j < aInner.size(uiRt); ++j) {
                    callArgs.push_back(aInner.getValueAtIndex(uiRt, j));
                  }
                }
              }
            }
            wVal.asObject(uiRt).asFunction(uiRt).call(uiRt, static_cast<const jsi::Value *>(callArgs.data()), callArgs.size());
          }
        }
        if (s->uiRunLoop_) s->uiRunLoop_->drainMicrotasks(uiRt);
      } catch (const jsi::JSError &e) {
        s->reportErrorToRN(uiRt, e);
      } catch (...) {
      }
    });
    return jsi::Value::undefined();
  });

  // runOnUISync(workletSer, argsSer?)
  setFn("runOnUISync", 3, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || !self->uiRuntime_ || count < 1) throw jsi::JSError(r, "[worklets] UI runtime unavailable");
    auto workletSer = extractSerializable(r, args[0], "runOnUISync worklet");
    std::shared_ptr<Serializable> argsSer = (count >= 2 && !args[1].isUndefined())
        ? extractSerializable(r, args[1], "runOnUISync args")
        : nullptr;

    std::shared_ptr<Serializable> resultSer;
    CapturedJSError err;
    {
      auto &uiRt = self->uiRuntime_->guardedRuntime();
      ScopedGuardedRuntimeAccess guard(uiRt);
      if (self->uiRunLoop_) self->uiRunLoop_->beginRootTask();
      try {
        auto fnVal = workletSer->toJSValue(uiRt);
        if (!fnVal.isObject() || !fnVal.asObject(uiRt).isFunction(uiRt)) {
          throw jsi::JSError(uiRt, "[worklets] runOnUISync target is not a function");
        }
        std::vector<jsi::Value> callArgs;
        if (argsSer) {
          auto aVal = argsSer->toJSValue(uiRt);
          if (aVal.isObject() && aVal.asObject(uiRt).isArray(uiRt)) {
            auto aArr = aVal.asObject(uiRt).asArray(uiRt);
            for (size_t i = 0; i < aArr.size(uiRt); ++i) callArgs.push_back(aArr.getValueAtIndex(uiRt, i));
          }
        }
        auto ret = fnVal.asObject(uiRt).asFunction(uiRt).call(
            uiRt, static_cast<const jsi::Value *>(callArgs.data()), callArgs.size());
        if (self->uiRunLoop_) self->uiRunLoop_->drainMicrotasks(uiRt);
        resultSer = self->encodeSerializable(uiRt, ret);
      } catch (const jsi::JSError &e) {
        err = captureJSError(uiRt, e);
        err.stack = formatRemoteStack(uiRt, err.stack);
      }
    }
    if (err.hasError) {
      auto custom = r.global().getProperty(r, "__reportFatalRemoteError");
      if (custom.isObject() && custom.asObject(r).isFunction(r)) {
        custom.asObject(r).asFunction(r).call(r, makeJSErrorObject(r, err), jsi::Value(true));
        return jsi::Value::undefined();
      }
      throwCapturedJSError(r, err);
    }
    return resultSer ? resultSer->toJSValue(r) : jsi::Value::undefined();
  });

  // runOnRNSync(fn, argsSer?)
  setFn("runOnRNSync", 3, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 1 || !args[0].isObject()) {
      throw jsi::JSError(r, "[Worklets] runOnRNSync requires a function");
    }
    auto fnObj = args[0].asObject(r);
    uint64_t handleId = 0;
    if (fnObj.hasNativeState<RemoteFunctionBrand>(r)) {
      handleId = fnObj.getNativeState<RemoteFunctionBrand>(r)->handleId();
    } else if (fnObj.isFunction(r) && std::this_thread::get_id() == self->rnThreadId_) {
      // Already on RN thread: call inline.
      std::vector<jsi::Value> callArgs;
      if (count >= 2 && !args[1].isUndefined()) {
        auto argsSer = extractSerializable(r, args[1], "runOnRNSync args");
        auto arrVal = argsSer->toJSValue(r);
        if (arrVal.isObject() && arrVal.asObject(r).isArray(r)) {
          auto arr = arrVal.asObject(r).asArray(r);
          for (size_t i = 0; i < arr.size(r); ++i) callArgs.push_back(arr.getValueAtIndex(r, i));
        }
      }
      return fnObj.asFunction(r).call(r, static_cast<const jsi::Value *>(callArgs.data()), callArgs.size());
    } else {
      throw jsi::JSError(r, "[Worklets] runOnRNSync target is not a valid RN function");
    }

    std::shared_ptr<Serializable> argsSer = (count >= 2 && !args[1].isUndefined())
        ? extractSerializable(r, args[1], "runOnRNSync args")
        : nullptr;

    struct SyncRNResult {
      std::shared_ptr<Serializable> value;
      CapturedJSError error;
    };
    auto prom = std::make_shared<std::promise<SyncRNResult>>();
    auto fut = prom->get_future();

    self->hooks_.scheduleOnRNThread([weakSelf, handleId, argsSer = std::move(argsSer), prom](jsi::Runtime &rnRt) {
      SyncRNResult out;
      auto s = weakSelf.lock();
      if (!s || !s->rnAlive_.load(std::memory_order_acquire)) {
        out.error.hasError = true;
        out.error.message = "[Worklets] RN runtime is not alive";
        prom->set_value(std::move(out));
        return;
      }
      std::shared_ptr<jsi::Function> fn;
      {
        MutexLock lock(s->remoteFnMu_);
        auto it = s->remoteFunctions_.find(handleId);
        if (it != s->remoteFunctions_.end()) fn = it->second;
      }
      if (!fn) {
        out.error.hasError = true;
        out.error.message = "[Worklets] Remote function handle was released";
        prom->set_value(std::move(out));
        return;
      }
      try {
        std::vector<jsi::Value> jsArgs;
        if (argsSer) {
          auto arrVal = argsSer->toJSValue(rnRt);
          if (arrVal.isObject() && arrVal.asObject(rnRt).isArray(rnRt)) {
            auto arr = arrVal.asObject(rnRt).asArray(rnRt);
            for (size_t i = 0; i < arr.size(rnRt); ++i) jsArgs.push_back(arr.getValueAtIndex(rnRt, i));
          }
        }
        auto ret = fn->call(rnRt, static_cast<const jsi::Value *>(jsArgs.data()), jsArgs.size());
        out.value = s->encodeSerializable(rnRt, ret);
      } catch (const jsi::JSError &e) {
        out.error = captureJSError(rnRt, e);
      }
      prom->set_value(std::move(out));
    });

    auto res = fut.get();
    if (res.error.hasError) {
      throwCapturedJSError(r, res.error);
    }
    return res.value ? res.value->toJSValue(r) : jsi::Value::undefined();
  });

  // registerCustomSerializable(determine, pack, unpack, typeId)
  setFn("registerCustomSerializable", 4, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 4) return jsi::Value::undefined();
    CustomSerializableEntry entry;
    entry.determine = extractSerializable(r, args[0], "determine");
    entry.pack = extractSerializable(r, args[1], "pack");
    entry.unpack = extractSerializable(r, args[2], "unpack");
    entry.typeId = args[3].isNumber() ? static_cast<int32_t>(args[3].asNumber()) : 0;
    MutexLock lock(self->customSerMu_);
    self->customSerializables_.push_back(std::move(entry));
    return jsi::Value::undefined();
  });

  // scheduleOnRN(fn, argsSer?)
  setFn("scheduleOnRN", 3, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 1 || !args[0].isObject()) return jsi::Value::undefined();
    auto fnObj = args[0].asObject(r);
    std::shared_ptr<Serializable> argsSer = (count >= 2 && !args[1].isUndefined())
        ? extractSerializable(r, args[1], "scheduleOnRN args")
        : nullptr;
    uint64_t handleId = 0;
    if (fnObj.hasNativeState<RemoteFunctionBrand>(r)) {
      handleId = fnObj.getNativeState<RemoteFunctionBrand>(r)->handleId();
    } else if (fnObj.isFunction(r) && fnObj.asFunction(r).isHostFunction(r)) {
      auto hf = fnObj.asFunction(r).getHostFunction(r);
      if (self->hooks_.scheduleOnRNThread) {
        self->hooks_.scheduleOnRNThread([hf = std::move(hf), argsSer = std::move(argsSer)](jsi::Runtime &rnRt) {
          try {
            std::vector<jsi::Value> jsArgs;
            if (argsSer) {
              auto arrVal = argsSer->toJSValue(rnRt);
              if (arrVal.isObject() && arrVal.asObject(rnRt).isArray(rnRt)) {
                auto arr = arrVal.asObject(rnRt).asArray(rnRt);
                for (size_t i = 0; i < arr.size(rnRt); ++i) jsArgs.push_back(arr.getValueAtIndex(rnRt, i));
              }
            }
            hf(rnRt, jsi::Value::undefined(), static_cast<const jsi::Value *>(jsArgs.data()), jsArgs.size());
          } catch (...) {
          }
        });
      }
      return jsi::Value::undefined();
    } else if (fnObj.isFunction(r)) {
      auto rk = r.global().getProperty(r, "__RUNTIME_KIND");
      if (rk.isNumber() && static_cast<int32_t>(rk.asNumber()) != 1) {
        std::string fnName = "anonymous";
        if (fnObj.hasProperty(r, "name")) {
          auto n = fnObj.getProperty(r, "name");
          if (n.isString() && !n.asString(r).utf8(r).empty()) fnName = n.asString(r).utf8(r);
        }
        throw jsi::JSError(
            r,
            "[Worklets] Locally defined function passed to scheduleOnRN (" + fnName + ").");
      }
      handleId = self->registerRemoteFunction(r, fnObj.asFunction(r));
    } else {
      return jsi::Value::undefined();
    }
    std::string callerStack = (count >= 3 && args[2].isString()) ? args[2].asString(r).utf8(r) : "";
    self->invokeRemoteFunctionOnRN(handleId, std::move(argsSer), std::move(callerStack));
    return jsi::Value::undefined();
  });

  // createWorkletRuntime
  setFn("createWorkletRuntime", 8, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    std::string rname = (count > 0 && args[0].isString()) ? args[0].asString(r).utf8(r) : "worker";
    std::shared_ptr<Serializable> initSer = (count > 1 && !args[1].isUndefined())
        ? extractSerializable(r, args[1], "initializer")
        : nullptr;

    bool abortable = (count > 7 && args[7].isBool() && args[7].getBool());
    int32_t id = 0;
    std::shared_ptr<WorkletRuntime> wrt;
    std::shared_ptr<UIRunLoop> workerLoop;
    {
      auto factory = [createFn = self->hooks_.createHermesRuntime, rname]() { return createFn(rname); };
      auto managed = std::make_shared<ManagedWorkletRuntime>(rname, RuntimeVariant::Worker, std::move(factory), self->coord_);
      managed->setBeforeDestroyCallback([](jsi::Runtime &grt) {
        RuntimePointerRegistry::shared().unregisterRuntime(&grt);
        clearPerRuntimeCaches(grt);
      });
      auto weakManaged = std::weak_ptr<ManagedWorkletRuntime>(managed);
      workerLoop = std::make_shared<UIRunLoop>(
          [weakManaged](std::function<void()> job) {
            if (auto m = weakManaged.lock()) {
              m->scheduleJob([job = std::move(job)](jsi::Runtime &, RuntimeMaterializationCache &) {
                job();
              });
            }
          });
      workerLoop->setClockProviders(self->hooks_.performanceNowMs, self->hooks_.timerTimestampMs);
      if (self->hooks_.consoleLog) {
        workerLoop->setConsoleHandler(self->hooks_.consoleLog);
      }
      workerLoop->setErrorReporter([weakSelf](jsi::Runtime &rt2, const jsi::JSError &e) {
        if (auto s = weakSelf.lock()) s->reportErrorToRN(rt2, e);
      });
      workerLoop->setConsoleForwarder([weakSelf](jsi::Runtime &r, const std::string &level, const jsi::Value *args, size_t count) {
        auto s = weakSelf.lock();
        if (!s || !s->hooks_.scheduleOnRNThread) return;
        auto encoded = std::make_shared<std::vector<std::shared_ptr<Serializable>>>();
        encoded->reserve(count);
        for (size_t i = 0; i < count; ++i) {
          try {
            encoded->push_back(s->encodeSerializable(r, args[i]));
          } catch (...) {
            encoded->push_back(std::make_shared<PrimitiveSerializable>(
                Serializable::ValueType::StringType, 0.0, false, JSIValueToStdString(r, args[i])));
          }
        }
        s->hooks_.scheduleOnRNThread([level, encoded](jsi::Runtime &rnRt) {
          try {
            auto cVal = rnRt.global().getProperty(rnRt, "console");
            if (!cVal.isObject()) return;
            auto cObj = cVal.asObject(rnRt);
            auto fnVal = cObj.getProperty(rnRt, level.c_str());
            if (!fnVal.isObject() || !fnVal.asObject(rnRt).isFunction(rnRt)) return;
            std::vector<jsi::Value> rnArgs;
            rnArgs.reserve(encoded->size());
            for (const auto &ser : *encoded) {
              rnArgs.push_back(ser ? ser->toJSValue(rnRt) : jsi::Value::undefined());
            }
            fnVal.asObject(rnRt).asFunction(rnRt).callWithThis(
                rnRt, cObj, static_cast<const jsi::Value *>(rnArgs.data()), rnArgs.size());
          } catch (...) {
          }
        });
      });
      MutexLock lock(self->runtimesMu_);
      id = self->nextRuntimeId_++;
      wrt = std::make_shared<WorkletRuntime>(id, rname, managed, workerLoop, abortable);
      self->workerRuntimes_.emplace(id, wrt);
    }

    bool enableEventLoop = (count <= 4) || !args[4].isBool() || args[4].getBool();
    RuntimePointerRegistry::shared().registerRuntime(&wrt->guardedRuntime(), wrt);
    {
      auto &wRt = wrt->guardedRuntime();
      wRt.global().setProperty(wRt, "global", wRt.global());
      wRt.global().setProperty(wRt, "__RUNTIME_KIND", jsi::Value(3));
      wRt.global().setProperty(wRt, "__RUNTIME_ID", jsi::Value(id));
      wRt.global().setProperty(wRt, "__RUNTIME_NAME", jsi::String::createFromUtf8(wRt, rname));
      wRt.global().setProperty(wRt, "_WORKLET", jsi::Value(true));
      if (enableEventLoop && workerLoop) {
        workerLoop->installGlobals(wRt, /*isUI=*/false);
      } else {
        wRt.global().setProperty(wRt, "WeakRef", jsi::Value::undefined());
      }
      self->installProxyOnRuntime(wRt, /*runtimeKind=*/3, id);
      if (initSer) {
        auto fnVal = initSer->toJSValue(wRt);
        if (fnVal.isObject() && fnVal.asObject(wRt).isFunction(wRt)) {
          fnVal.asObject(wRt).asFunction(wRt).call(wRt);
        }
      }
    }

    auto jsObj = jsi::Object(r);
    jsObj.setNativeState(r, std::make_shared<WorkletRuntimeJSBrand>(wrt));
    jsObj.setProperty(r, "name", jsi::String::createFromUtf8(r, rname));
    jsObj.setProperty(r, "runtimeId", jsi::Value(id));
    std::string label = "[WorkletRuntime \"" + rname + "\"]";
    jsObj.setProperty(
        r,
        "toString",
        jsi::Function::createFromHostFunction(
            r,
            jsi::PropNameID::forAscii(r, "toString"),
            0,
            [label](jsi::Runtime &rt2, const jsi::Value &, const jsi::Value *, size_t) {
              return jsi::String::createFromUtf8(rt2, label);
            }));
    return jsObj;
  });

  // abortWorkletRuntime (non-blocking: lets running job finish, drops pending jobs & rejects their promises)
  setFn("abortWorkletRuntime", 1, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 1 || !args[0].isNumber()) return jsi::Value(false);
    int32_t id = static_cast<int32_t>(args[0].asNumber());
    if (id == 2) {
      throw jsi::JSError(r, "[Worklets] Cannot abort the UI Runtime: only Worker Runtimes can be aborted.");
    }
    if (id <= 1) return jsi::Value(false);
    std::shared_ptr<WorkletRuntime> target;
    {
      MutexLock lock(self->runtimesMu_);
      if (self->abortedRuntimeNames_.count(id) > 0) {
        return jsi::Value(true);
      }
      auto it = self->workerRuntimes_.find(id);
      if (it == self->workerRuntimes_.end()) {
        return jsi::Value(false);
      }
      target = it->second.lock();
      if (!target) {
        self->workerRuntimes_.erase(it);
        return jsi::Value(false);
      }
      if (!target->abortable()) {
        throw jsi::JSError(r, "[Worklets] Worklet Runtime must be created with `abortable: true` to be aborted.");
      }
      self->abortedRuntimeNames_[id] = target->name();
      self->workerRuntimes_.erase(it);
    }
    if (!target) return jsi::Value(false);
    if (target->runLoop()) target->runLoop()->halt();
    target->managed()->requestAbort();
    return jsi::Value(true);
  });

  // isRuntimeAlive
  setFn("isRuntimeAlive", 1, [weakSelf](jsi::Runtime &, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 1 || !args[0].isNumber()) return jsi::Value(false);
    auto rtPtr = self->findRuntimeById(static_cast<int32_t>(args[0].asNumber()));
    return jsi::Value(rtPtr && rtPtr->managed() && rtPtr->managed()->isAlive());
  });

  // runOnRuntimeSync / runOnRuntimeSyncWithId
  auto runOnRtSyncImpl = [weakSelf](jsi::Runtime &r, std::shared_ptr<WorkletRuntime> target, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || !target || !target->managed()->isAlive() || count < 2) {
      throw jsi::JSError(r, "[Worklets] The Worklet Runtime was aborted or destroyed before the worklet finished.");
    }
    auto workletSer = extractSerializable(r, args[1], "runOnRuntimeSync worklet");
    std::shared_ptr<Serializable> argsSer = (count >= 3 && !args[2].isUndefined())
        ? extractSerializable(r, args[2], "runOnRuntimeSync args")
        : nullptr;
    std::shared_ptr<Serializable> resultSer;
    CapturedJSError err;
    {
      auto &tRt = target->guardedRuntime();
      ScopedGuardedRuntimeAccess guard(tRt);
      if (target->runLoop()) target->runLoop()->beginRootTask();
      try {
        auto fnVal = workletSer->toJSValue(tRt);
        std::vector<jsi::Value> callArgs;
        if (argsSer) {
          auto aVal = argsSer->toJSValue(tRt);
          if (aVal.isObject() && aVal.asObject(tRt).isArray(tRt)) {
            auto aArr = aVal.asObject(tRt).asArray(tRt);
            for (size_t i = 0; i < aArr.size(tRt); ++i) callArgs.push_back(aArr.getValueAtIndex(tRt, i));
          }
        }
        auto ret = fnVal.asObject(tRt).asFunction(tRt).call(
            tRt, static_cast<const jsi::Value *>(callArgs.data()), callArgs.size());
        if (target->runLoop()) target->runLoop()->drainMicrotasks(tRt);
        resultSer = self->encodeSerializable(tRt, ret);
      } catch (const jsi::JSError &e) {
        err = captureJSError(tRt, e);
        err.stack = formatRemoteStack(tRt, err.stack);
      }
    }
    if (err.hasError) {
      auto custom = r.global().getProperty(r, "__reportFatalRemoteError");
      if (custom.isObject() && custom.asObject(r).isFunction(r)) {
        custom.asObject(r).asFunction(r).call(r, makeJSErrorObject(r, err), jsi::Value(true));
        return jsi::Value::undefined();
      }
      throwCapturedJSError(r, err);
    }
    return resultSer ? resultSer->toJSValue(r) : jsi::Value::undefined();
  };

  setFn("runOnRuntimeSync", 4, [runOnRtSyncImpl](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    if (count < 2 || !args[0].isObject() || !args[0].asObject(r).hasNativeState<WorkletRuntimeJSBrand>(r)) {
      throw jsi::JSError(r, "[worklets] Invalid WorkletRuntime");
    }
    auto target = args[0].asObject(r).getNativeState<WorkletRuntimeJSBrand>(r)->runtime();
    return runOnRtSyncImpl(r, target, args, count);
  });

  setFn("runOnRuntimeSyncWithId", 4, [weakSelf, runOnRtSyncImpl](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 2 || !args[0].isNumber()) throw jsi::JSError(r, "[Worklets] Invalid runtimeId");
    int32_t id = static_cast<int32_t>(args[0].asNumber());
    auto target = self->findRuntimeById(id);
    if (!target) {
      bool wasAborted = false;
      {
        MutexLock lock(self->runtimesMu_);
        wasAborted = self->abortedRuntimeNames_.count(id) > 0;
      }
      if (!wasAborted) {
        throw jsi::JSError(r, "[Worklets] runOnRuntimeSyncWithId: no worklet runtime found for id " + std::to_string(id));
      }
    }
    return runOnRtSyncImpl(r, target, args, count);
  });

  // createSynchronizable / isSynchronizable
  setFn("createSynchronizable", 2, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    bool isFixed = (count >= 2 && args[1].isBool() && args[1].getBool());
    std::shared_ptr<SynchronizableCell> cell;
    if (isFixed) {
      bool isBool = (count > 0 && args[0].isBool());
      double num = (count > 0 && args[0].isNumber()) ? args[0].asNumber() : 0.0;
      bool b = (count > 0 && args[0].isBool()) ? args[0].getBool() : false;
      cell = std::make_shared<SynchronizableCell>(true, num, b, isBool);
    } else {
      auto ser = self->encodeSerializable(r, argAt(args, count, 0));
      cell = std::make_shared<SynchronizableCell>(std::move(ser));
    }
    return makeSynchronizableJSObject(r, std::move(cell), weakSelf);
  });

  setFn("isSynchronizable", 1, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    if (count < 1 || !args[0].isObject()) return jsi::Value(false);
    return jsi::Value(args[0].asObject(r).hasNativeState<SynchronizableBrand>(r));
  });

  // createShareable / isShareable (backed by ShareableHostMachine, P1 & P3)
  setFn("createShareable", 5, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
    int32_t hostRtId = (count > 0 && args[0].isNumber()) ? static_cast<int32_t>(args[0].asNumber()) : 2;
    auto initialSer = (count > 1 && !args[1].isUndefined())
        ? extractSerializable(r, args[1], "createShareable initial")
        : Serializable::undefined();
    std::shared_ptr<Serializable> hostDec = (count > 3 && !args[3].isUndefined())
        ? extractSerializable(r, args[3], "createShareable hostDecorator")
        : nullptr;
    std::shared_ptr<Serializable> guestDec = (count > 4 && !args[4].isUndefined())
        ? extractSerializable(r, args[4], "createShareable guestDecorator")
        : nullptr;
    auto cell = std::make_shared<ShareableCell>(hostRtId, std::move(initialSer), std::move(hostDec), std::move(guestDec), weakSelf);
    bool initSync = (count > 2 && args[2].isBool() && args[2].getBool());
    if (initSync) {
      if (auto target = self->findRuntimeById(hostRtId)) {
        if (target->managed()->isAlive()) {
          auto &hostRt = target->guardedRuntime();
          (void)cell->getOrCreateHostObject(hostRt);
        }
      }
    }
    return makeShareableJSObject(r, std::move(cell), weakSelf);
  });

  setFn("isShareable", 1, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    if (count < 1 || !args[0].isObject()) return jsi::Value(false);
    auto obj = args[0].asObject(r);
    return jsi::Value(obj.hasNativeState<ShareableGuestBrand>(r) || obj.hasNativeState<ShareableHostBrand>(r));
  });

  // scheduleOnRuntime / scheduleOnRuntimeWithId
  auto scheduleOnRtImpl = [weakSelf](jsi::Runtime &r, std::shared_ptr<WorkletRuntime> target, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 2) return jsi::Value::undefined();
    if (!target || !target->managed()->isAlive()) {
      std::string rname = target ? target->name() : "";
      if (rname.empty() && args[0].isNumber()) {
        MutexLock lock(self->runtimesMu_);
        auto it = self->abortedRuntimeNames_.find(static_cast<int32_t>(args[0].asNumber()));
        if (it != self->abortedRuntimeNames_.end()) rname = it->second;
      }
      if (!rname.empty()) {
        try {
          auto c = r.global().getProperty(r, "console");
          if (c.isObject()) {
            auto warn = c.asObject(r).getProperty(r, "warn");
            if (warn.isObject() && warn.asObject(r).isFunction(r)) {
              warn.asObject(r).asFunction(r).callWithThis(
                  r, c.asObject(r),
                  jsi::String::createFromUtf8(r, "[Worklets] Dropped work scheduled on the aborted Worklet Runtime \"" + rname + "\"."));
            }
          }
        } catch (...) {
        }
      }
      return jsi::Value::undefined();
    }
    auto workletSer = extractSerializable(r, args[1], "scheduleOnRuntime worklet");
    std::shared_ptr<Serializable> argsSer = (count >= 3 && !args[2].isUndefined())
        ? extractSerializable(r, args[2], "scheduleOnRuntime args")
        : nullptr;
    auto runTask = [weakSelf, target, workletSer = std::move(workletSer), argsSer = std::move(argsSer)](jsi::Runtime &tRt) {
      try {
        auto fnVal = workletSer->toJSValue(tRt);
        std::vector<jsi::Value> callArgs;
        if (argsSer) {
          auto aVal = argsSer->toJSValue(tRt);
          if (aVal.isObject() && aVal.asObject(tRt).isArray(tRt)) {
            auto aArr = aVal.asObject(tRt).asArray(tRt);
            for (size_t i = 0; i < aArr.size(tRt); ++i) callArgs.push_back(aArr.getValueAtIndex(tRt, i));
          }
        }
        fnVal.asObject(tRt).asFunction(tRt).call(
            tRt, static_cast<const jsi::Value *>(callArgs.data()), callArgs.size());
        if (target->runLoop()) {
          target->runLoop()->drainMicrotasks(tRt);
        }
      } catch (const jsi::JSError &e) {
        if (auto s = weakSelf.lock()) s->reportErrorToRN(tRt, e);
      } catch (...) {
      }
    };
    if (target->id() == 2 && self->uiScheduler_) {
      self->uiScheduler_->scheduleOnUI([target, runTask = std::move(runTask)]() mutable {
        if (target->managed()->isAlive()) {
          runTask(target->guardedRuntime());
        }
      });
    } else {
      target->managed()->scheduleJob([runTask = std::move(runTask)](
                                         jsi::Runtime &tRt, RuntimeMaterializationCache &) mutable {
        runTask(tRt);
      });
    }
    return jsi::Value::undefined();
  };

  setFn("scheduleOnRuntime", 6, [scheduleOnRtImpl](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    if (count < 2 || !args[0].isObject() || !args[0].asObject(r).hasNativeState<WorkletRuntimeJSBrand>(r)) {
      return jsi::Value::undefined();
    }
    return scheduleOnRtImpl(r, args[0].asObject(r).getNativeState<WorkletRuntimeJSBrand>(r)->runtime(), args, count);
  });

  setFn("scheduleOnRuntimeWithId", 6, [weakSelf, scheduleOnRtImpl](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 2 || !args[0].isNumber()) return jsi::Value::undefined();
    int32_t id = static_cast<int32_t>(args[0].asNumber());
    auto target = self->findRuntimeById(id);
    if (!target) {
      bool wasAborted = false;
      {
        MutexLock lock(self->runtimesMu_);
        wasAborted = self->abortedRuntimeNames_.count(id) > 0;
      }
      if (!wasAborted) {
        throw jsi::JSError(r, "[Worklets] scheduleOnRuntimeWithId: no worklet runtime found for id " + std::to_string(id));
      }
    }
    return scheduleOnRtImpl(r, target, args, count);
  });

  // runOnUIAsync / runOnRuntimeAsync / runOnRuntimeAsyncWithId
  auto runAsyncOnTarget = [weakSelf](jsi::Runtime &r, std::shared_ptr<WorkletRuntime> target, const jsi::Value &wArg, const jsi::Value &aArg) -> jsi::Value {
    auto self = weakSelf.lock();
    auto workletSer = extractSerializable(r, wArg, "runAsync worklet");
    std::shared_ptr<Serializable> argsSer = !aArg.isUndefined() ? extractSerializable(r, aArg, "runAsync args") : nullptr;

    struct AsyncSettler {
      std::shared_ptr<jsi::Function> resolve;
      std::shared_ptr<jsi::Function> reject;
    };
    auto settler = std::make_shared<AsyncSettler>();
    auto pCtor = r.global().getPropertyAsFunction(r, "Promise");
    auto exec = jsi::Function::createFromHostFunction(
        r, jsi::PropNameID::forAscii(r, "executor"), 2,
        [settler](jsi::Runtime &rt2, const jsi::Value &, const jsi::Value *pargs, size_t pcount) {
          if (pcount >= 2 && pargs[0].isObject() && pargs[1].isObject()) {
            settler->resolve = std::make_shared<jsi::Function>(pargs[0].asObject(rt2).asFunction(rt2));
            settler->reject = std::make_shared<jsi::Function>(pargs[1].asObject(rt2).asFunction(rt2));
          }
          return jsi::Value::undefined();
        });
    auto promise = pCtor.callAsConstructor(r, exec);

    if (!self || !target || !target->managed()->isAlive()) {
      CapturedJSError e;
      e.hasError = true;
      e.message = "[Worklets] The Worklet Runtime was aborted or destroyed before the worklet finished.";
      if (settler->reject) settler->reject->call(r, makeJSErrorObject(r, e));
      return promise;
    }

    auto machine = std::make_shared<AsyncCallMachine>();

    // RAII guard: mirrors specs/async-call/AsyncCall.tla TargetAbortOrDestroy when a queued
    // runAsync job is dropped by abortWorkletRuntime() or runtime destruction before StartRun.
    struct AsyncAbortGuard {
      std::weak_ptr<FrameCoreEngine> weakSelf;
      std::shared_ptr<AsyncCallMachine> machine;
      std::shared_ptr<AsyncSettler> settler;
      AsyncAbortGuard(
          std::weak_ptr<FrameCoreEngine> ws,
          std::shared_ptr<AsyncCallMachine> m,
          std::shared_ptr<AsyncSettler> st)
          : weakSelf(std::move(ws)), machine(std::move(m)), settler(std::move(st)) {}
      AsyncAbortGuard(const AsyncAbortGuard &) = delete;
      AsyncAbortGuard &operator=(const AsyncAbortGuard &) = delete;
      ~AsyncAbortGuard() {
        auto s = weakSelf.lock();
        if (!s || !machine) return;
        bool callerAlive = s->rnAlive_.load(std::memory_order_acquire);
        auto tr = machine->apply(AsyncCallEvent::TargetAbortOrDestroy, callerAlive);
        if (tr.shouldPostSettle && s->hooks_.scheduleOnRNThread) {
          auto m = machine;
          auto st = settler;
          auto ws = weakSelf;
          s->hooks_.scheduleOnRNThread([ws, m, st](jsi::Runtime &rnRt) {
            auto s2 = ws.lock();
            bool alive = s2 && s2->rnAlive_.load(std::memory_order_acquire);
            auto res = m->apply(AsyncCallEvent::SettleOnCaller, alive);
            if (res.shouldExecuteSettle && st->reject) {
              CapturedJSError e;
              e.hasError = true;
              e.message = "[Worklets] The Worklet Runtime was aborted or destroyed before the worklet finished.";
              st->reject->call(rnRt, makeJSErrorObject(rnRt, e));
            }
            if (res.shouldReleasePromise) {
              st->resolve.reset();
              st->reject.reset();
            }
          });
        }
      }
    };
    auto abortGuard = std::make_shared<AsyncAbortGuard>(weakSelf, machine, settler);

    auto runJob = [weakSelf, target, machine, settler, abortGuard, workletSer = std::move(workletSer), argsSer = std::move(argsSer)](
                      jsi::Runtime &tRt) {
      auto s = weakSelf.lock();
      if (!s || !machine->apply(AsyncCallEvent::StartRun).accepted) return;
      std::shared_ptr<Serializable> resSer;
      CapturedJSError err;
      try {
        auto fnVal = workletSer->toJSValue(tRt);
        std::vector<jsi::Value> callArgs;
        if (argsSer) {
          auto aVal = argsSer->toJSValue(tRt);
          if (aVal.isObject() && aVal.asObject(tRt).isArray(tRt)) {
            auto aArr = aVal.asObject(tRt).asArray(tRt);
            for (size_t i = 0; i < aArr.size(tRt); ++i) callArgs.push_back(aArr.getValueAtIndex(tRt, i));
          }
        }
        auto ret = fnVal.asObject(tRt).asFunction(tRt).call(
            tRt, static_cast<const jsi::Value *>(callArgs.data()), callArgs.size());
        if (target->runLoop()) target->runLoop()->drainMicrotasks(tRt);
        resSer = s->encodeSerializable(tRt, ret);
      } catch (const jsi::JSError &e) {
        err = captureJSError(tRt, e);
      }
      bool callerAlive = s->rnAlive_.load(std::memory_order_acquire);
      auto fin = machine->apply(AsyncCallEvent::FinishRun, callerAlive);
      if (fin.shouldPostSettle && s->hooks_.scheduleOnRNThread) {
        s->hooks_.scheduleOnRNThread([weakSelf, machine, settler, resSer = std::move(resSer), err = std::move(err)](jsi::Runtime &rnRt) {
          auto s2 = weakSelf.lock();
          bool alive = s2 && s2->rnAlive_.load(std::memory_order_acquire);
          auto st = machine->apply(AsyncCallEvent::SettleOnCaller, alive);
          if (st.shouldExecuteSettle) {
            if (err.hasError) {
              if (settler->reject) settler->reject->call(rnRt, makeJSErrorObject(rnRt, err));
            } else {
              if (settler->resolve) settler->resolve->call(rnRt, resSer ? resSer->toJSValue(rnRt) : jsi::Value::undefined());
            }
          }
          if (st.shouldReleasePromise) {
            settler->resolve.reset();
            settler->reject.reset();
          }
        });
      }
    };

    if (target->id() == 2 && self->uiScheduler_) {
      self->uiScheduler_->scheduleOnUI([target, runJob = std::move(runJob)]() mutable {
        if (target->managed()->isAlive()) {
          runJob(target->guardedRuntime());
        }
      });
    } else {
      target->managed()->scheduleJob([runJob = std::move(runJob)](jsi::Runtime &tRt, RuntimeMaterializationCache &) mutable {
        runJob(tRt);
      });
    }
    return promise;
  };

  setFn("runOnUIAsync", 3, [weakSelf, runAsyncOnTarget](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    return runAsyncOnTarget(r, self ? self->uiRuntime_ : nullptr, argAt(args, count, 0), argAt(args, count, 1));
  });

  setFn("runOnRuntimeAsync", 4, [runAsyncOnTarget](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    if (count < 2 || !args[0].isObject() || !args[0].asObject(r).hasNativeState<WorkletRuntimeJSBrand>(r)) {
      throw jsi::JSError(r, "[worklets] Invalid WorkletRuntime");
    }
    auto target = args[0].asObject(r).getNativeState<WorkletRuntimeJSBrand>(r)->runtime();
    return runAsyncOnTarget(r, target, argAt(args, count, 1), argAt(args, count, 2));
  });

  setFn("runOnRuntimeAsyncWithId", 4, [weakSelf, runAsyncOnTarget](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    int32_t id = (count > 0 && args[0].isNumber()) ? static_cast<int32_t>(args[0].asNumber()) : -1;
    auto target = self ? self->findRuntimeById(id) : nullptr;
    if (!target) {
      bool wasAborted = false;
      if (self) {
        MutexLock lock(self->runtimesMu_);
        wasAborted = self->abortedRuntimeNames_.count(id) > 0;
      }
      if (!wasAborted) {
        throw jsi::JSError(r, "[Worklets] scheduleOnRuntimeWithId: no worklet runtime found for id " + std::to_string(id));
      }
    }
    return runAsyncOnTarget(r, target, argAt(args, count, 1), argAt(args, count, 2));
  });

  // Holders for Reanimated (StableApi.h)
  setFn("getUIRuntimeHolder", 0, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || !self->uiRuntime_) throw jsi::JSError(r, "[worklets] UI runtime not installed");
    auto obj = jsi::Object(r);
    obj.setNativeState(r, std::make_shared<WorkletRuntimeHolderBrand>(self->uiRuntime_));
    return obj;
  });

  setFn("getUISchedulerHolder", 0, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || !self->uiScheduler_) throw jsi::JSError(r, "[worklets] UI scheduler not installed");
    auto obj = jsi::Object(r);
    obj.setNativeState(r, std::make_shared<UISchedulerHolderBrand>(self->uiScheduler_));
    return obj;
  });

  // Feature flags & utilities
  setFn("getStaticFeatureFlag", 1, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 1 || !args[0].isString()) return jsi::Value(false);
    auto name = args[0].asString(r).utf8(r);
    auto it = self->hooks_.staticFeatureFlags.find(name);
    return jsi::Value(it != self->hooks_.staticFeatureFlags.end() ? it->second : false);
  });

  setFn("setDynamicFeatureFlag", 2, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 2 || !args[0].isString()) return jsi::Value::undefined();
    MutexLock lock(self->flagsMu_);
    self->dynamicFlags_[args[0].asString(r).utf8(r)] = args[1].getBool();
    return jsi::Value::undefined();
  });

  setFn("getDynamicFeatureFlag", 1, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 1 || !args[0].isString()) return jsi::Value(false);
    MutexLock lock(self->flagsMu_);
    auto it = self->dynamicFlags_.find(args[0].asString(r).utf8(r));
    return jsi::Value(it != self->dynamicFlags_.end() ? it->second : false);
  });

  setFn("toggleSlowAnimationsOnUIRuntime", 1, [weakSelf](jsi::Runtime &, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || !self->uiRunLoop_) return jsi::Value(false);
    bool isSlow = (count > 0 && args[0].isBool()) ? args[0].getBool() : false;
    return jsi::Value(self->uiRunLoop_->toggleSlowAnimations(isSlow));
  });

  setFn("getCurrentThreadId", 0, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
    std::ostringstream oss;
    oss << std::this_thread::get_id();
    return jsi::String::createFromUtf8(r, oss.str());
  });

  setFn("callMicrotasks", 0, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
    auto self = weakSelf.lock();
    if (self && self->uiRunLoop_) {
      self->uiRunLoop_->drainMicrotasks(r);
    } else {
      r.drainMicrotasks();
    }
    return jsi::Value::undefined();
  });

  setFn("setSerializableMapping", 2, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 2 || !args[0].isObject()) return jsi::Value::undefined();
    auto keyObj = args[0].asObject(r);
    auto ser = self->encodeSerializable(r, args[1]);
    try {
      keyObj.setNativeState(r, std::make_shared<MappedSerializableBrand>(std::move(ser)));
    } catch (...) {
    }
    return jsi::Value::undefined();
  });

  setFn("removeSerializableMapping", 1, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    if (count < 1 || !args[0].isObject()) return jsi::Value::undefined();
    auto keyObj = args[0].asObject(r);
    if (keyObj.hasNativeState<MappedSerializableBrand>(r)) {
      keyObj.getNativeState<MappedSerializableBrand>(r)->clear();
    }
    return jsi::Value::undefined();
  });

  setFn("makeWeakSerializableRef", 1, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    if (count < 1 || !args[0].isObject() || !args[0].asObject(r).hasNativeState<SerializableBrand>(r)) {
      throw jsi::JSError(r, "[Worklets] makeWeakSerializableRef expects a serializable.");
    }
    auto marker = jsi::Object(r);
    auto ser = args[0].asObject(r).getNativeState<SerializableBrand>(r)->serializable();
    marker.setNativeState(r, std::make_shared<WeakSerializableBrand>(ser));
    return marker;
  });

  setFn("derefWeakSerializableRef", 1, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || count < 1 || !args[0].isObject()) return jsi::Value::undefined();
    auto obj = args[0].asObject(r);
    if (!obj.hasNativeState<WeakSerializableBrand>(r)) return jsi::Value::undefined();
    auto ser = obj.getNativeState<WeakSerializableBrand>(r)->lock();
    if (!ser) return jsi::Value::undefined();
    return self->wrapSerializableRef(r, std::move(ser));
  });

  setFn("reportFatalErrorOnJS", 3, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
    auto self = weakSelf.lock();
    if (!self || !self->hooks_.scheduleOnRNThread) return jsi::Value::undefined();
    CapturedJSError err;
    err.hasError = true;
    err.message = (count > 0 && args[0].isString()) ? args[0].asString(r).utf8(r) : "";
    err.stack = (count > 1 && args[1].isString()) ? args[1].asString(r).utf8(r) : "";
    err.name = (count > 2 && args[2].isString()) ? args[2].asString(r).utf8(r) : "Error";
    self->hooks_.scheduleOnRNThread([err = std::move(err)](jsi::Runtime &rnRt) {
      try {
        auto eu = rnRt.global().getProperty(rnRt, "ErrorUtils");
        if (eu.isObject()) {
          auto report = eu.asObject(rnRt).getProperty(rnRt, "reportFatalError");
          if (report.isObject() && report.asObject(rnRt).isFunction(rnRt)) {
            report.asObject(rnRt).asFunction(rnRt).call(rnRt, makeJSErrorObject(rnRt, err));
          }
        }
      } catch (...) {
      }
    });
    return jsi::Value::undefined();
  });

  for (const char *alias : {
           "createSerializableBoolean",
           "createSerializableNumber",
           "createSerializableString",
           "createSerializableNull",
           "createSerializableUndefined",
           "createSerializableBigInt",
           "createSerializableObject",
           "createSerializableArray",
       }) {
    setFn(alias, 1, [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
      auto self = weakSelf.lock();
      if (!self) throw jsi::JSError(r, "[worklets] Engine destroyed");
      auto ser = self->encodeSerializable(r, argAt(args, count, 0));
      return self->wrapSerializableRef(r, std::move(ser));
    });
  }

  // Reload test helpers (RUNTIME_TEST_FLAG)
  rt.global().setProperty(
      rt,
      "__stashSerializableForReload",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, "__stashSerializableForReload"),
          1,
          [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
            if (count >= 1) {
              auto ser = extractSerializable(r, args[0], "stash");
              MutexLock lock(gReloadStashMu);
              gReloadStash.push_back(std::move(ser));
            }
            return jsi::Value::undefined();
          }));

  rt.global().setProperty(
      rt,
      "__takeSerializablesStashedForReload",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, "__takeSerializablesStashedForReload"),
          0,
          [weakSelf](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
            auto self = weakSelf.lock();
            std::vector<std::shared_ptr<Serializable>> taken;
            {
              MutexLock lock(gReloadStashMu);
              taken.swap(gReloadStash);
              gReloadTakenWeak.clear();
              for (const auto &s : taken) {
                gReloadTakenWeak.push_back(s);
              }
            }
            auto arr = jsi::Array(r, taken.size());
            for (size_t i = 0; i < taken.size(); ++i) {
              arr.setValueAtIndex(r, i, self ? self->wrapSerializableRef(r, taken[i]) : jsi::Value::undefined());
            }
            return arr;
          }));

  rt.global().setProperty(
      rt,
      "__countLiveSerializablesTakenAfterReload",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, "__countLiveSerializablesTakenAfterReload"),
          0,
          [](jsi::Runtime &, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
            MutexLock lock(gReloadStashMu);
            size_t live = 0;
            for (const auto &w : gReloadTakenWeak) {
              if (!w.expired()) ++live;
            }
            return jsi::Value(static_cast<double>(live));
          }));

  rt.global().setProperty(rt, "__workletsModuleProxy", proxy);
  rt.global().setProperty(rt, "__frameCore", proxy);
}

} // namespace worklets
