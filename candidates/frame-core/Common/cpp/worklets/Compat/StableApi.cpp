// Clean-room implementation of StableApi.h 0.12.1 for frame-core.
// Reanimated 4.8.0 compiles and links directly against these symbols.
#include <worklets/Compat/StableApi.h>
#include <worklets/Core/FrameCoreEngine.h>
#include <worklets/Core/RuntimeRegistry.h>

#include <jsi/jsi.h>

#include <stdexcept>

namespace jsi = facebook::jsi;

namespace worklets {

namespace {

class UndefinedSerializable final : public Serializable {
 public:
  UndefinedSerializable() : Serializable(ValueType::UndefinedType) {}
  jsi::Value toJSValue(jsi::Runtime &) override {
    return jsi::Value::undefined();
  }
};

} // namespace

Serializable::~Serializable() = default;

std::shared_ptr<Serializable> Serializable::undefined() {
  static const auto instance = std::make_shared<UndefinedSerializable>();
  return instance;
}

std::shared_ptr<WorkletRuntime> getWorkletRuntimeFromHolder(jsi::Runtime &rt, const jsi::Object &holder) {
  if (!holder.hasNativeState<WorkletRuntimeHolderBrand>(rt)) {
    throw jsi::JSError(rt, "[worklets] Object is not a valid WorkletRuntime holder");
  }
  return holder.getNativeState<WorkletRuntimeHolderBrand>(rt)->runtime();
}

std::shared_ptr<UIScheduler> getUISchedulerFromHolder(jsi::Runtime &rt, const jsi::Object &holder) {
  if (!holder.hasNativeState<UISchedulerHolderBrand>(rt)) {
    throw jsi::JSError(rt, "[worklets] Object is not a valid UIScheduler holder");
  }
  return holder.getNativeState<UISchedulerHolderBrand>(rt)->scheduler();
}

jsi::Runtime &getJSIRuntimeFromWorkletRuntime(const std::shared_ptr<WorkletRuntime> &workletRuntime) {
  if (!workletRuntime) {
    throw std::runtime_error("[worklets] Null WorkletRuntime");
  }
  // P2: returns the GuardedRuntime&, NEVER a raw jsi::Runtime&.
  return workletRuntime->guardedRuntime();
}

std::weak_ptr<WorkletRuntime> getWeakRuntimeFromJSIRuntime(jsi::Runtime &rt) {
  return RuntimePointerRegistry::shared().find(&rt);
}

void scheduleOnUI(const std::shared_ptr<UIScheduler> &uiScheduler, const std::function<void()> &job) {
  if (uiScheduler && job) {
    uiScheduler->scheduleOnUI(job);
  }
}

bool isOnUIThread(const std::shared_ptr<UIScheduler> &uiScheduler) {
  return uiScheduler ? uiScheduler->isOnUIThread() : false;
}

std::string JSIValueToStdString(jsi::Runtime &rt, const jsi::Value &value) {
  return value.toString(rt).utf8(rt);
}

std::shared_ptr<Serializable> extractSerializable(
    jsi::Runtime &rt,
    const jsi::Value &value,
    const std::string &errorMessage) {
  if (value.isObject()) {
    auto obj = value.asObject(rt);
    if (obj.hasNativeState<SerializableBrand>(rt)) {
      return obj.getNativeState<SerializableBrand>(rt)->serializable();
    }
  }
  if (auto eng = FrameCoreEngine::current()) {
    return eng->encodeSerializable(rt, value);
  }
  throw jsi::JSError(rt, errorMessage.empty() ? "[worklets] Expected a SerializableRef" : errorMessage);
}

std::shared_ptr<Serializable> extractSerializable(
    jsi::Runtime &rt,
    const jsi::Value &value,
    const std::string &errorMessage,
    Serializable::ValueType expectedType) {
  auto ser = extractSerializable(rt, value, errorMessage);
  if (!ser) {
    throw jsi::JSError(rt, errorMessage.empty() ? "[worklets] Serializable ValueType mismatch" : errorMessage);
  }
  bool ok = (ser->valueType() == expectedType) ||
      (expectedType == Serializable::ValueType::ObjectType &&
       ser->valueType() == Serializable::ValueType::WorkletType);
  if (!ok) {
    throw jsi::JSError(rt, errorMessage.empty() ? "[worklets] Serializable ValueType mismatch" : errorMessage);
  }
  return ser;
}

void runSyncOnRuntime(
    const std::shared_ptr<WorkletRuntime> &workletRuntime,
    const std::shared_ptr<Serializable> &worklet) {
  if (auto eng = FrameCoreEngine::current()) {
    eng->runSyncWorklet(workletRuntime, worklet, nullptr, 0);
  }
}

void runSyncOnRuntime(
    const std::shared_ptr<WorkletRuntime> &workletRuntime,
    const std::shared_ptr<Serializable> &worklet,
    const jsi::Value &arg0) {
  if (auto eng = FrameCoreEngine::current()) {
    eng->runSyncWorklet(workletRuntime, worklet, &arg0, 1);
  }
}

void runSyncOnRuntime(
    const std::shared_ptr<WorkletRuntime> &workletRuntime,
    const std::shared_ptr<Serializable> &worklet,
    const jsi::Value &arg0,
    const jsi::Value &arg1) {
  if (auto eng = FrameCoreEngine::current()) {
    jsi::Value args[2] = {
        jsi::Value(workletRuntime->guardedRuntime(), arg0),
        jsi::Value(workletRuntime->guardedRuntime(), arg1),
    };
    eng->runSyncWorklet(workletRuntime, worklet, args, 2);
  }
}

void runSyncOnRuntime(const std::shared_ptr<WorkletRuntime> &workletRuntime, const jsi::Function &worklet) {
  if (auto eng = FrameCoreEngine::current()) {
    eng->runSyncFunction(workletRuntime, worklet, nullptr, 0);
  }
}

void runSyncOnRuntime(
    const std::shared_ptr<WorkletRuntime> &workletRuntime,
    const jsi::Function &worklet,
    const jsi::Value &arg0) {
  if (auto eng = FrameCoreEngine::current()) {
    eng->runSyncFunction(workletRuntime, worklet, &arg0, 1);
  }
}

void installRequestAnimationFrame(
    jsi::Runtime &uiRuntime,
    const RequestAnimationFrameHostFunction &requestAnimationFrame) {
  if (auto eng = FrameCoreEngine::current()) {
    eng->installRequestAnimationFrame(uiRuntime, requestAnimationFrame);
  }
}

} // namespace worklets
