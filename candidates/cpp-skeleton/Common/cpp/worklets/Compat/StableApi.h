// Public C++ surface that react-native-reanimated 4.8 compiles against.
// Declarations follow docs/INTERFACE.md section 4 (stable API 0.12.1).
// This skeleton implements none of the behaviour yet; see StableApi.cpp.
#pragma once

#define WORKLETS_STABLE_API_VERSION "0.12.1"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace facebook::jsi {
class Runtime;
class Value;
class Object;
class Function;
} // namespace facebook::jsi

namespace worklets {

class WorkletRuntime;
class UIScheduler;

/// A value captured on one runtime that can be materialised on another.
class Serializable {
 public:
  /// Kinds of serialized values. Enumerator order is part of the interface.
  enum class ValueType : std::uint8_t {
    UndefinedType,
    NullType,
    BooleanType,
    NumberType,
    BigIntType,
    StringType,
    ObjectType,
    ArrayType,
    MapType,
    SetType,
    WorkletType,
    RemoteFunctionType,
    HandleType, // kept for interface compatibility
    HostObjectType,
    HostFunctionType,
    ArrayBufferType,
    TurboModuleLikeType,
    ImportType,
    SynchronizableType,
    CustomType,
    SymbolType, // kept for interface compatibility
    ShareableType,
    ErrorType,
    RegExpType,
  };

  explicit Serializable(ValueType valueType) : valueType_(valueType) {}
  virtual ~Serializable();

  /// Creates the value in `rt`.
  virtual facebook::jsi::Value toJSValue(facebook::jsi::Runtime &rt) = 0;

  ValueType valueType() const {
    return valueType_;
  }

  /// Shared `undefined` value.
  static std::shared_ptr<Serializable> undefined();

 protected:
  ValueType valueType_;
};

std::shared_ptr<WorkletRuntime> getWorkletRuntimeFromHolder(facebook::jsi::Runtime &rt, const facebook::jsi::Object &holder);
std::shared_ptr<UIScheduler> getUISchedulerFromHolder(facebook::jsi::Runtime &rt, const facebook::jsi::Object &holder);
facebook::jsi::Runtime &getJSIRuntimeFromWorkletRuntime(const std::shared_ptr<WorkletRuntime> &workletRuntime);
std::weak_ptr<WorkletRuntime> getWeakRuntimeFromJSIRuntime(facebook::jsi::Runtime &rt);

void scheduleOnUI(const std::shared_ptr<UIScheduler> &uiScheduler, const std::function<void()> &job);
bool isOnUIThread(const std::shared_ptr<UIScheduler> &uiScheduler);

std::string JSIValueToStdString(facebook::jsi::Runtime &rt, const facebook::jsi::Value &value);

std::shared_ptr<Serializable>
extractSerializable(facebook::jsi::Runtime &rt, const facebook::jsi::Value &value, const std::string &errorMessage);
std::shared_ptr<Serializable> extractSerializable(
    facebook::jsi::Runtime &rt,
    const facebook::jsi::Value &value,
    const std::string &errorMessage,
    Serializable::ValueType expectedType);

void runSyncOnRuntime(const std::shared_ptr<WorkletRuntime> &workletRuntime, const std::shared_ptr<Serializable> &worklet);
void runSyncOnRuntime(
    const std::shared_ptr<WorkletRuntime> &workletRuntime,
    const std::shared_ptr<Serializable> &worklet,
    const facebook::jsi::Value &arg0);
void runSyncOnRuntime(
    const std::shared_ptr<WorkletRuntime> &workletRuntime,
    const std::shared_ptr<Serializable> &worklet,
    const facebook::jsi::Value &arg0,
    const facebook::jsi::Value &arg1);
void runSyncOnRuntime(const std::shared_ptr<WorkletRuntime> &workletRuntime, const facebook::jsi::Function &worklet);
void runSyncOnRuntime(
    const std::shared_ptr<WorkletRuntime> &workletRuntime,
    const facebook::jsi::Function &worklet,
    const facebook::jsi::Value &arg0);

using RequestAnimationFrameHostFunction =
    std::function<void(facebook::jsi::Runtime &rt, const facebook::jsi::Value &callback)>;
void installRequestAnimationFrame(
    facebook::jsi::Runtime &uiRuntime,
    const RequestAnimationFrameHostFunction &requestAnimationFrame);

} // namespace worklets
