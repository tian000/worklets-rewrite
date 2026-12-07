// Skeleton implementation of the stable API. Everything that needs a real
// runtime throws until the candidate implements it.
#include <worklets/Compat/StableApi.h>

#include <jsi/jsi.h>

#include <stdexcept>

namespace jsi = facebook::jsi;

namespace worklets {

class WorkletRuntime {};
class UIScheduler {};

namespace {

[[noreturn]] void notImplemented(const char *name) {
  throw std::logic_error(std::string("[worklets cpp-skeleton] ") + name + " is not implemented yet");
}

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

std::shared_ptr<WorkletRuntime> getWorkletRuntimeFromHolder(jsi::Runtime &, const jsi::Object &) {
  notImplemented("getWorkletRuntimeFromHolder");
}

std::shared_ptr<UIScheduler> getUISchedulerFromHolder(jsi::Runtime &, const jsi::Object &) {
  notImplemented("getUISchedulerFromHolder");
}

jsi::Runtime &getJSIRuntimeFromWorkletRuntime(const std::shared_ptr<WorkletRuntime> &) {
  notImplemented("getJSIRuntimeFromWorkletRuntime");
}

std::weak_ptr<WorkletRuntime> getWeakRuntimeFromJSIRuntime(jsi::Runtime &) {
  return {};
}

void scheduleOnUI(const std::shared_ptr<UIScheduler> &, const std::function<void()> &) {
  notImplemented("scheduleOnUI");
}

bool isOnUIThread(const std::shared_ptr<UIScheduler> &) {
  notImplemented("isOnUIThread");
}

std::string JSIValueToStdString(jsi::Runtime &rt, const jsi::Value &value) {
  return value.toString(rt).utf8(rt);
}

std::shared_ptr<Serializable> extractSerializable(jsi::Runtime &, const jsi::Value &, const std::string &) {
  notImplemented("extractSerializable");
}

std::shared_ptr<Serializable>
extractSerializable(jsi::Runtime &, const jsi::Value &, const std::string &, Serializable::ValueType) {
  notImplemented("extractSerializable");
}

void runSyncOnRuntime(const std::shared_ptr<WorkletRuntime> &, const std::shared_ptr<Serializable> &) {
  notImplemented("runSyncOnRuntime");
}

void runSyncOnRuntime(const std::shared_ptr<WorkletRuntime> &, const std::shared_ptr<Serializable> &, const jsi::Value &) {
  notImplemented("runSyncOnRuntime");
}

void runSyncOnRuntime(
    const std::shared_ptr<WorkletRuntime> &,
    const std::shared_ptr<Serializable> &,
    const jsi::Value &,
    const jsi::Value &) {
  notImplemented("runSyncOnRuntime");
}

void runSyncOnRuntime(const std::shared_ptr<WorkletRuntime> &, const jsi::Function &) {
  notImplemented("runSyncOnRuntime");
}

void runSyncOnRuntime(const std::shared_ptr<WorkletRuntime> &, const jsi::Function &, const jsi::Value &) {
  notImplemented("runSyncOnRuntime");
}

void installRequestAnimationFrame(jsi::Runtime &, const RequestAnimationFrameHostFunction &) {
  notImplemented("installRequestAnimationFrame");
}

} // namespace worklets
