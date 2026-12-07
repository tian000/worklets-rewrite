#pragma once

#include <worklets/Core/FrameCoreEngine.h>

#include <cstring>
#include <future>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace worklets {

namespace jsi = facebook::jsi;

inline std::string formatRemoteStack(facebook::jsi::Runtime &rt, const std::string &rawStack) {
  std::string rtName = "UI";
  try {
    auto rn = rt.global().getProperty(rt, "__RUNTIME_NAME");
    if (rn.isString()) rtName = rn.asString(rt).utf8(rt);
  } catch (...) {
  }
  std::string tag = "at [" + rtName + "]: ";
  std::string out;
  std::istringstream iss(rawStack);
  std::string line;
  bool first = true;
  while (std::getline(iss, line)) {
    if (!first) out += "\n";
    first = false;
    auto pos = line.find("at ");
    if (pos != std::string::npos && line.find("at [") == std::string::npos) {
      out += line.substr(0, pos) + tag + line.substr(pos + 3);
    } else {
      out += line;
    }
  }
  if (out.find("at [") == std::string::npos) {
    if (!out.empty()) out += "\n";
    out += "    " + tag + "anonymous";
  }
  return out;
}

inline const jsi::Value &argAt(const jsi::Value *args, size_t count, size_t idx) {
  static const jsi::Value kUndef = jsi::Value::undefined();
  return idx < count ? args[idx] : kUndef;
}

// --- Synchronizable Cell -----------------------------------------------------

class SynchronizableCell {
 public:
  SynchronizableCell(bool isFixed, double fixedNum, bool fixedBool, bool isBool)
      : isFixed_(isFixed), isBool_(isBool), fixedNum_(fixedNum), fixedBool_(fixedBool) {}

  explicit SynchronizableCell(std::shared_ptr<Serializable> initial)
      : isFixed_(false), value_(std::move(initial)) {}

  bool isFixed() const noexcept { return isFixed_; }
  bool isBool() const noexcept { return isBool_; }

  jsi::Value getDirty(jsi::Runtime &rt) {
    if (isFixed_) {
      if (isBool_) return jsi::Value(fixedBool_.load(std::memory_order_acquire));
      return jsi::Value(fixedNum_.load(std::memory_order_acquire));
    }
    std::shared_ptr<Serializable> snap;
    {
      MutexLock lock(valueMu_);
      snap = value_;
    }
    return snap ? snap->toJSValue(rt) : jsi::Value::undefined();
  }

  jsi::Value getBlocking(jsi::Runtime &rt) {
    std::lock_guard<std::recursive_mutex> lock(blockingMu_);
    return getDirty(rt);
  }

  void setDirty(jsi::Runtime &rt, const jsi::Value &val) {
    if (!isFixed_) {
      throw jsi::JSError(rt, "[worklets] setDirty is only available on fixedType Synchronizables");
    }
    // Wait for any foreign lock() holder (fast path when unlocked or owned by current thread)
    uint64_t self = currentThreadToken();
    uint64_t holder = lockOwner_.load(std::memory_order_acquire);
    if (holder != 0 && holder != self) {
      std::lock_guard<std::recursive_mutex> lock(blockingMu_);
      if (isBool_) {
        fixedBool_.store(val.getBool(), std::memory_order_release);
      } else {
        fixedNum_.store(val.asNumber(), std::memory_order_release);
      }
      return;
    }
    if (isBool_) {
      fixedBool_.store(val.getBool(), std::memory_order_release);
    } else {
      fixedNum_.store(val.asNumber(), std::memory_order_release);
    }
  }

  void setBlocking(jsi::Runtime &rt, FrameCoreEngine &engine, const jsi::Value &val) {
    std::lock_guard<std::recursive_mutex> lock(blockingMu_);
    jsi::Value nextVal = jsi::Value::undefined();
    if (val.isObject() && val.asObject(rt).isFunction(rt)) {
      auto prev = getDirty(rt);
      nextVal = val.asObject(rt).asFunction(rt).call(rt, prev);
    } else {
      nextVal = jsi::Value(rt, val);
    }
    if (isFixed_) {
      if (isBool_) {
        fixedBool_.store(nextVal.getBool(), std::memory_order_release);
      } else {
        fixedNum_.store(nextVal.asNumber(), std::memory_order_release);
      }
      return;
    }
    auto ser = engine.encodeSerializable(rt, nextVal);
    MutexLock vlock(valueMu_);
    value_ = std::move(ser);
  }

  void lock() {
    blockingMu_.lock();
    ++lockDepth_;
    lockOwner_.store(currentThreadToken(), std::memory_order_release);
  }
  void unlock() {
    if (--lockDepth_ == 0) {
      lockOwner_.store(0, std::memory_order_release);
    }
    blockingMu_.unlock();
  }

 private:
  bool isFixed_ = false;
  bool isBool_ = false;
  std::atomic<double> fixedNum_{0.0};
  std::atomic<bool> fixedBool_{false};
  std::atomic<uint64_t> lockOwner_{0};
  uint32_t lockDepth_ = 0;
  std::recursive_mutex blockingMu_;
  Mutex valueMu_;
  std::shared_ptr<Serializable> value_ FC_GUARDED_BY(valueMu_);
};

class SynchronizableBrand final : public jsi::NativeState {
 public:
  explicit SynchronizableBrand(std::shared_ptr<SynchronizableCell> cell) : cell_(std::move(cell)) {}
  const std::shared_ptr<SynchronizableCell> &cell() const noexcept { return cell_; }

 private:
  std::shared_ptr<SynchronizableCell> cell_;
};


jsi::Object makeSynchronizableJSObject(
    jsi::Runtime &rt,
    std::shared_ptr<SynchronizableCell> cell,
    std::weak_ptr<FrameCoreEngine> weakEngine);

// --- Remote Function Token & Brand (P3: releases RN handle when ALL refs drop) ---

class RemoteFunctionToken {
 public:
  RemoteFunctionToken(uint64_t handleId, std::function<void(uint64_t)> onRelease)
      : handleId_(handleId), onRelease_(std::move(onRelease)) {}

  ~RemoteFunctionToken() {
    if (onRelease_ && handleId_ != 0) {
      onRelease_(handleId_);
    }
  }

  uint64_t handleId() const noexcept { return handleId_; }

 private:
  uint64_t handleId_;
  std::function<void(uint64_t)> onRelease_;
};

class RemoteFunctionBrand final : public jsi::NativeState {
 public:
  explicit RemoteFunctionBrand(std::shared_ptr<RemoteFunctionToken> token) : token_(std::move(token)) {}
  uint64_t handleId() const noexcept { return token_ ? token_->handleId() : 0; }
  const std::shared_ptr<RemoteFunctionToken> &token() const noexcept { return token_; }

 private:
  std::shared_ptr<RemoteFunctionToken> token_;
};

// --- Generic Serializable implementations backed by single representation ----

class PrimitiveSerializable final : public Serializable {
 public:
  explicit PrimitiveSerializable(ValueType vt, double num = 0.0, bool b = false, std::string str = {})
      : Serializable(vt), num_(num), bool_(b), str_(std::move(str)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    if (valueType_ == ValueType::UndefinedType) return jsi::Value::undefined();
    if (valueType_ == ValueType::NullType) return jsi::Value::null();
    if (valueType_ == ValueType::BooleanType) return jsi::Value(bool_);
    if (valueType_ == ValueType::NumberType) return jsi::Value(num_);
    if (valueType_ == ValueType::StringType) return jsi::String::createFromUtf8(rt, str_);
    if (valueType_ == ValueType::BigIntType) {
      auto bi = rt.global().getPropertyAsFunction(rt, "BigInt");
      return bi.call(rt, jsi::String::createFromUtf8(rt, str_));
    }
    return jsi::Value::undefined();
  }

 private:
  double num_;
  bool bool_;
  std::string str_;
};

// --- Shareable Cell (backed by ShareableHostMachine, P1 & P3) ----------------

class ShareableCell;

/// P3: the host object holds only a weak_ptr to its ShareableCell, so they cannot form a cycle.
class ShareableHostBrand final : public jsi::NativeState {
 public:
  explicit ShareableHostBrand(std::weak_ptr<ShareableCell> cell) : cell_(std::move(cell)) {}
  std::shared_ptr<ShareableCell> lock() const { return cell_.lock(); }

 private:
  std::weak_ptr<ShareableCell> cell_;
};

class ShareableCell : public std::enable_shared_from_this<ShareableCell> {
 public:
  ShareableCell(
      int32_t hostRuntimeId,
      std::shared_ptr<Serializable> initial,
      std::shared_ptr<Serializable> hostDecorator,
      std::shared_ptr<Serializable> guestDecorator,
      std::weak_ptr<FrameCoreEngine> engine)
      : hostRuntimeId_(hostRuntimeId),
        initial_(std::move(initial)),
        hostDecorator_(std::move(hostDecorator)),
        guestDecorator_(std::move(guestDecorator)),
        engine_(std::move(engine)) {}

  ~ShareableCell() {
    // P3: ShareableCell holds no JSI values. The host JS object lives solely in
    // hostRt.global().__shareableHosts Map, so if the host runtime is already destroyed,
    // Hermes already freed it; if still alive, remove our key on the host thread.
    uint64_t cid = cellId_;
    auto eng = engine_.lock();
    if (!eng) return;
    auto removeOnHost = [cid](jsi::Runtime &hostRt) {
      try {
        auto hostsVal = hostRt.global().getProperty(hostRt, "__shareableHosts");
        if (hostsVal.isObject()) {
          hostsVal.asObject(hostRt).getPropertyAsFunction(hostRt, "delete").callWithThis(
              hostRt, hostsVal.asObject(hostRt), static_cast<double>(cid));
        }
      } catch (...) {
      }
    };
    if (hostRuntimeId_ == 2 && eng->uiScheduler()) {
      auto uiRt = eng->uiRuntime();
      if (uiRt && uiRt->managed()->isAlive()) {
        eng->uiScheduler()->scheduleOnUI([uiRt, removeOnHost = std::move(removeOnHost)]() {
          if (uiRt->managed()->isAlive()) removeOnHost(uiRt->guardedRuntime());
        });
      }
    } else if (auto target = eng->findRuntimeById(hostRuntimeId_)) {
      if (target->managed() && target->managed()->isAlive()) {
        target->managed()->scheduleJob([removeOnHost = std::move(removeOnHost)](jsi::Runtime &hostRt, RuntimeMaterializationCache &) {
          removeOnHost(hostRt);
        });
      }
    }
  }

  int32_t hostRuntimeId() const noexcept { return hostRuntimeId_; }
  const std::shared_ptr<Serializable> &guestDecorator() const noexcept { return guestDecorator_; }
  ShareableHostMachine &machine() noexcept { return machine_; }

  /// Must be called while owning `hostRt` (the host runtime).
  void enqueueAsyncWrite(std::shared_ptr<Serializable> argSer) {
    MutexLock lock(pendingMu_);
    pendingAsyncWrites_.push_back(std::move(argSer));
  }

  void drainAsyncWrites(jsi::Runtime &hostRt, const std::shared_ptr<WorkletRuntime> &target) {
    std::vector<std::shared_ptr<Serializable>> batch;
    {
      MutexLock lock(pendingMu_);
      batch.swap(pendingAsyncWrites_);
    }
    if (batch.empty()) return;
    auto hostObj = getOrCreateHostObject(hostRt);
    for (auto &argSer : batch) {
      auto decoded = argSer ? argSer->toJSValue(hostRt) : jsi::Value::undefined();
      if (decoded.isObject() && decoded.asObject(hostRt).isFunction(hostRt)) {
        auto prev = hostObj.getProperty(hostRt, "value");
        auto next = decoded.asObject(hostRt).asFunction(hostRt).call(hostRt, prev);
        hostObj.setProperty(hostRt, "value", next);
      } else {
        hostObj.setProperty(hostRt, "value", decoded);
      }
    }
    if (target && target->runLoop()) target->runLoop()->drainMicrotasks(hostRt);
  }

  jsi::Object getOrCreateHostObject(jsi::Runtime &hostRt) {
    auto hostsVal = hostRt.global().getProperty(hostRt, "__shareableHosts");
    if (hostsVal.isObject()) {
      auto existing = hostsVal.asObject(hostRt).getPropertyAsFunction(hostRt, "get").callWithThis(
          hostRt, hostsVal.asObject(hostRt), static_cast<double>(cellId_));
      if (existing.isObject()) {
        return existing.asObject(hostRt);
      }
    } else {
      auto mapObj = hostRt.global().getPropertyAsFunction(hostRt, "Map").callAsConstructor(hostRt).asObject(hostRt);
      hostRt.global().setProperty(hostRt, "__shareableHosts", mapObj);
      hostsVal = std::move(mapObj);
    }

    machine_.apply(ShareableHostEvent::HostOnFirstUse);
    auto obj = jsi::Object(hostRt);
    obj.setProperty(hostRt, "__shareableRef", jsi::Value(true));
    obj.setProperty(hostRt, "isHost", jsi::Value(true));
    obj.setNativeState(hostRt, std::make_shared<ShareableHostBrand>(weak_from_this()));
    obj.setProperty(hostRt, "value", initial_ ? initial_->toJSValue(hostRt) : jsi::Value::undefined());

    jsi::Object finalObj = std::move(obj);
    if (hostDecorator_) {
      auto dec = hostDecorator_->toJSValue(hostRt);
      if (dec.isObject() && dec.asObject(hostRt).isFunction(hostRt)) {
        auto res = dec.asObject(hostRt).asFunction(hostRt).call(hostRt, finalObj);
        if (res.isObject()) {
          finalObj = res.asObject(hostRt);
        }
      }
    }
    hostsVal.asObject(hostRt).getPropertyAsFunction(hostRt, "set").callWithThis(
        hostRt, hostsVal.asObject(hostRt), static_cast<double>(cellId_), finalObj);
    return finalObj;
  }

 private:
  uint64_t cellId_ = nextWorkletId();
  int32_t hostRuntimeId_;
  ShareableHostMachine machine_;
  std::shared_ptr<Serializable> initial_;
  std::shared_ptr<Serializable> hostDecorator_;
  std::shared_ptr<Serializable> guestDecorator_;
  std::weak_ptr<FrameCoreEngine> engine_;
  Mutex pendingMu_;
  std::vector<std::shared_ptr<Serializable>> pendingAsyncWrites_;
};

class ShareableGuestBrand final : public jsi::NativeState {
 public:
  explicit ShareableGuestBrand(std::shared_ptr<ShareableCell> cell) : cell_(std::move(cell)) {
    if (cell_) cell_->machine().apply(ShareableHostEvent::CreateGuest);
  }
  ~ShareableGuestBrand() override {
    if (cell_) cell_->machine().apply(ShareableHostEvent::ReleaseGuest);
  }
  const std::shared_ptr<ShareableCell> &cell() const noexcept { return cell_; }

 private:
  std::shared_ptr<ShareableCell> cell_;
};


jsi::Object makeShareableJSObject(
    jsi::Runtime &rt,
    std::shared_ptr<ShareableCell> cell,
    std::weak_ptr<FrameCoreEngine> weakEngine);

class ShareableSerializable final : public Serializable {
 public:
  ShareableSerializable(std::shared_ptr<ShareableCell> cell, std::weak_ptr<FrameCoreEngine> engine)
      : Serializable(ValueType::ShareableType), cell_(std::move(cell)), engine_(std::move(engine)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    return makeShareableJSObject(rt, cell_, engine_);
  }

 private:
  std::shared_ptr<ShareableCell> cell_;
  std::weak_ptr<FrameCoreEngine> engine_;
};

/// NativeState attached to Babel worklet functions so each JS worklet instance
/// keeps a stable workletId forever (P5) and caches its encoded BabelWorkletSerializable:
/// - strong shared_ptr when the worklet does NOT capture a RemoteFunction (no cycle possible; O(1) cache hit)
/// - weak_ptr when it DOES capture a RemoteFunction (avoids a JS->native->RemoteFunction->JS cycle, P3)
class BabelWorkletIdBrand final : public jsi::NativeState {
 public:
  BabelWorkletIdBrand(uint64_t id, std::shared_ptr<Serializable> strongCached)
      : id_(id), strongCached_(std::move(strongCached)) {}
  BabelWorkletIdBrand(uint64_t id, std::weak_ptr<Serializable> weakCached)
      : id_(id), weakCached_(std::move(weakCached)) {}
  uint64_t id() const noexcept { return id_; }
  std::shared_ptr<Serializable> cached() const noexcept {
    if (strongCached_) return strongCached_;
    return weakCached_.lock();
  }
  void updateWeak(std::weak_ptr<Serializable> w) noexcept {
    strongCached_.reset();
    weakCached_ = std::move(w);
  }
  void updateStrong(std::shared_ptr<Serializable> s) noexcept {
    weakCached_.reset();
    strongCached_ = std::move(s);
  }

 private:
  uint64_t id_;
  std::shared_ptr<Serializable> strongCached_;
  std::weak_ptr<Serializable> weakCached_;
};

/// NativeState attached by setSerializableMapping(key, value) so encodeSerializable
/// resolves mappings in O(1) C++ without calling JS WeakMap.prototype.get (P6).
class MappedSerializableBrand final : public jsi::NativeState {
 public:
  explicit MappedSerializableBrand(std::shared_ptr<Serializable> s) : ser_(std::move(s)) {}
  const std::shared_ptr<Serializable> &serializable() const noexcept { return ser_; }
  void clear() noexcept { ser_.reset(); }

 private:
  std::shared_ptr<Serializable> ser_;
};

class HostObjectSerializable final : public Serializable {
 public:
  explicit HostObjectSerializable(std::shared_ptr<jsi::HostObject> ho)
      : Serializable(ValueType::HostObjectType), ho_(std::move(ho)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    return jsi::Object::createFromHostObject(rt, ho_);
  }

 private:
  std::shared_ptr<jsi::HostObject> ho_;
};

class SynchronizableSerializable final : public Serializable {
 public:
  SynchronizableSerializable(std::shared_ptr<SynchronizableCell> cell, std::weak_ptr<FrameCoreEngine> engine)
      : Serializable(ValueType::SynchronizableType), cell_(std::move(cell)), engine_(std::move(engine)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    return makeSynchronizableJSObject(rt, cell_, engine_);
  }

 private:
  std::shared_ptr<SynchronizableCell> cell_;
  std::weak_ptr<FrameCoreEngine> engine_;
};

class SymbolSerializable final : public Serializable {
 public:
  SymbolSerializable(std::string key, bool isGlobal)
      : Serializable(ValueType::SymbolType), key_(std::move(key)), isGlobal_(isGlobal) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto symObj = rt.global().getPropertyAsObject(rt, "Symbol");
    if (isGlobal_) {
      return symObj.getPropertyAsFunction(rt, "for").callWithThis(
          rt, symObj, jsi::String::createFromUtf8(rt, key_));
    }
    return symObj.asFunction(rt).call(rt, jsi::String::createFromUtf8(rt, key_));
  }

 private:
  std::string key_;
  bool isGlobal_;
};

class RemoteFunctionSerializable final : public Serializable {
 public:
  using LookupFn = std::function<std::shared_ptr<jsi::Function>(uint64_t)>;

  RemoteFunctionSerializable(
      std::shared_ptr<RemoteFunctionToken> token,
      std::string name,
      LookupFn lookupOnRN,
      int32_t originKind = 1)
      : Serializable(ValueType::RemoteFunctionType),
        token_(std::move(token)),
        name_(std::move(name)),
        lookupOnRN_(std::move(lookupOnRN)),
        originKind_(originKind) {}

  uint64_t handleId() const noexcept { return token_ ? token_->handleId() : 0; }

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto rk = rt.global().getProperty(rt, "__RUNTIME_KIND");
    int32_t curKind = rk.isNumber() ? static_cast<int32_t>(rk.asNumber()) : 1;
    if (curKind == 1) {
      if (originKind_ == 1 && lookupOnRN_) {
        if (auto orig = lookupOnRN_(handleId())) {
          return jsi::Value(rt, *orig);
        }
      }
      auto marker = jsi::Object(rt);
      marker.setProperty(rt, "__remoteFunction", jsi::Value(true));
      marker.setNativeState(rt, std::make_shared<RemoteFunctionBrand>(token_));
      return marker;
    }
    auto fnName = name_.empty() ? "anonymous" : name_;
    auto fn = jsi::Function::createFromHostFunction(
        rt,
        jsi::PropNameID::forUtf8(rt, fnName),
        0,
        [fnName](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
          std::string rtName = "UI";
          auto rn = r.global().getProperty(r, "__RUNTIME_NAME");
          if (rn.isString()) rtName = rn.asString(r).utf8(r);
          throw jsi::JSError(
              r,
              "[Worklets] Tried to synchronously call a Remote Function. " + fnName +
                  " on the " + rtName + " Runtime.");
        });
    fn.setNativeState(rt, std::make_shared<RemoteFunctionBrand>(token_));
    fn.setProperty(rt, "__remoteFunction", jsi::Value(true));
    return fn;
  }

 private:
  std::shared_ptr<RemoteFunctionToken> token_;
  std::string name_;
  LookupFn lookupOnRN_;
  int32_t originKind_;
};

class TurboModuleLikeSerializable final : public Serializable {
 public:
  TurboModuleLikeSerializable(
      std::vector<std::pair<std::string, std::shared_ptr<Serializable>>> ownProps,
      std::shared_ptr<jsi::HostObject> protoHostObj)
      : Serializable(ValueType::TurboModuleLikeType),
        ownProps_(std::move(ownProps)),
        protoHostObj_(std::move(protoHostObj)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto protoVal = jsi::Object::createFromHostObject(rt, protoHostObj_);
    auto objCtor = rt.global().getPropertyAsObject(rt, "Object");
    auto createFn = objCtor.getPropertyAsFunction(rt, "create");
    auto obj = createFn.callWithThis(rt, objCtor, protoVal).asObject(rt);
    for (const auto &kv : ownProps_) {
      obj.setProperty(
          rt,
          jsi::PropNameID::forUtf8(rt, kv.first),
          kv.second ? kv.second->toJSValue(rt) : jsi::Value::undefined());
    }
    return obj;
  }

 private:
  std::vector<std::pair<std::string, std::shared_ptr<Serializable>>> ownProps_;
  std::shared_ptr<jsi::HostObject> protoHostObj_;
};

class ErrorSerializable final : public Serializable {
 public:
  ErrorSerializable(std::string name, std::string message, std::string stack)
      : Serializable(ValueType::ErrorType),
        name_(std::move(name)),
        message_(std::move(message)),
        stack_(std::move(stack)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    CapturedJSError err;
    err.hasError = true;
    err.name = name_;
    err.message = message_;
    err.stack = stack_;
    return makeJSErrorObject(rt, err);
  }

 private:
  std::string name_;
  std::string message_;
  std::string stack_;
};

class RegExpSerializable final : public Serializable {
 public:
  RegExpSerializable(std::string pattern, std::string flags)
      : Serializable(ValueType::RegExpType), pattern_(std::move(pattern)), flags_(std::move(flags)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto ctor = rt.global().getPropertyAsFunction(rt, "RegExp");
    return ctor.callAsConstructor(
        rt, jsi::String::createFromUtf8(rt, pattern_), jsi::String::createFromUtf8(rt, flags_));
  }

 private:
  std::string pattern_;
  std::string flags_;
};

class HostFunctionSerializable final : public Serializable {
 public:
  HostFunctionSerializable(std::string name, jsi::HostFunctionType fn)
      : Serializable(ValueType::HostFunctionType), name_(std::move(name)), fn_(std::move(fn)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    return jsi::Function::createFromHostFunction(
        rt, jsi::PropNameID::forUtf8(rt, name_.empty() ? "hostFunction" : name_), 0, fn_);
  }

 private:
  std::string name_;
  jsi::HostFunctionType fn_;
};

class SizedSerializable {
 public:
  virtual ~SizedSerializable() = default;
  virtual size_t byteSize() const noexcept = 0;
};

class ArrayBufferViewSerializable final : public Serializable, public SizedSerializable {
 public:
  ArrayBufferViewSerializable(
      TypedArrayKind kind,
      std::vector<uint8_t> bufferBytes,
      size_t byteOffset,
      size_t byteLength)
      : Serializable(ValueType::ArrayBufferType),
        kind_(kind),
        buffer_(std::make_shared<OwnedMutableBuffer>(std::move(bufferBytes))),
        byteOffset_(byteOffset),
        byteLength_(byteLength) {}

  size_t byteSize() const noexcept override {
    return sizeof(ArrayBufferViewSerializable) + sizeof(OwnedMutableBuffer) + (buffer_ ? buffer_->size() : 0);
  }

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto targetBuf = std::make_shared<OwnedMutableBuffer>(buffer_ ? buffer_->bytes() : std::vector<uint8_t>{});
    auto ab = rt.createArrayBuffer(std::move(targetBuf));
    const char *ctorName = detail::typedArrayCtorName(kind_);
    auto viewCtor = rt.global().getPropertyAsFunction(rt, ctorName);
    if (kind_ == TypedArrayKind::DataView) {
      return viewCtor.callAsConstructor(
          rt, ab, static_cast<double>(byteOffset_), static_cast<double>(byteLength_));
    }
    size_t elemSize = detail::typedArrayElementSize(kind_);
    return viewCtor.callAsConstructor(
        rt, ab, static_cast<double>(byteOffset_), static_cast<double>(byteLength_ / elemSize));
  }

 private:
  TypedArrayKind kind_;
  std::shared_ptr<OwnedMutableBuffer> buffer_;
  size_t byteOffset_;
  size_t byteLength_;
};

class WeakSerializableBrand final : public jsi::NativeState {
 public:
  explicit WeakSerializableBrand(std::weak_ptr<Serializable> weak) : weak_(std::move(weak)) {}
  std::shared_ptr<Serializable> lock() const { return weak_.lock(); }

 private:
  std::weak_ptr<Serializable> weak_;
};

class ArrayBufferSerializable final : public Serializable, public SizedSerializable {
 public:
  explicit ArrayBufferSerializable(std::vector<uint8_t> data)
      : Serializable(ValueType::ArrayBufferType),
        buffer_(std::make_shared<OwnedMutableBuffer>(std::move(data))) {}

  size_t byteSize() const noexcept override {
    return sizeof(ArrayBufferSerializable) + sizeof(OwnedMutableBuffer) + (buffer_ ? buffer_->size() : 0);
  }

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto targetBuf = std::make_shared<OwnedMutableBuffer>(buffer_ ? buffer_->bytes() : std::vector<uint8_t>{});
    return rt.createArrayBuffer(std::move(targetBuf));
  }

 private:
  std::shared_ptr<OwnedMutableBuffer> buffer_;
};

class ArraySerializable final : public Serializable, public SizedSerializable {
 public:
  explicit ArraySerializable(std::vector<std::shared_ptr<Serializable>> elems)
      : Serializable(ValueType::ArrayType), elems_(std::move(elems)) {}

  const std::vector<std::shared_ptr<Serializable>> &elements() const noexcept { return elems_; }

  size_t byteSize() const noexcept override {
    size_t total = sizeof(ArraySerializable) + elems_.capacity() * sizeof(std::shared_ptr<Serializable>);
    for (const auto &e : elems_) {
      if (auto *s = dynamic_cast<const SizedSerializable *>(e.get())) total += s->byteSize();
    }
    return total;
  }

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto arr = jsi::Array(rt, elems_.size());
    for (size_t i = 0; i < elems_.size(); ++i) {
      arr.setValueAtIndex(rt, i, elems_[i] ? elems_[i]->toJSValue(rt) : jsi::Value::undefined());
    }
    return arr;
  }

 private:
  std::vector<std::shared_ptr<Serializable>> elems_;
};

class CustomSerializableObj final : public Serializable {
 public:
  CustomSerializableObj(std::shared_ptr<Serializable> packed, std::shared_ptr<Serializable> unpack)
      : Serializable(ValueType::CustomType), packed_(std::move(packed)), unpack_(std::move(unpack)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto unpackedVal = packed_ ? packed_->toJSValue(rt) : jsi::Value::undefined();
    if (unpack_) {
      auto fnVal = unpack_->toJSValue(rt);
      if (fnVal.isObject() && fnVal.asObject(rt).isFunction(rt)) {
        return fnVal.asObject(rt).asFunction(rt).call(rt, unpackedVal);
      }
    }
    return unpackedVal;
  }

 private:
  std::shared_ptr<Serializable> packed_;
  std::shared_ptr<Serializable> unpack_;
};

class ObjectSerializable final : public Serializable, public SizedSerializable {
 public:
  explicit ObjectSerializable(
      std::vector<std::pair<std::string, std::shared_ptr<Serializable>>> props,
      std::shared_ptr<jsi::NativeState> nativeState = nullptr,
      bool persistRemote = false)
      : Serializable(ValueType::ObjectType),
        objectId_(persistRemote ? nextWorkletId() : 0),
        props_(std::move(props)),
        nativeState_(std::move(nativeState)),
        persistRemote_(persistRemote) {}

  size_t byteSize() const noexcept override {
    size_t total = sizeof(ObjectSerializable) +
        props_.capacity() * sizeof(std::pair<std::string, std::shared_ptr<Serializable>>);
    for (const auto &kv : props_) {
      total += kv.first.capacity();
      if (auto *s = dynamic_cast<const SizedSerializable *>(kv.second.get())) total += s->byteSize();
    }
    return total;
  }

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto cache = getSharedCacheForRuntime(rt);
    if (persistRemote_) {
      auto it = cache->objectCache.find(objectId_);
      if (it != cache->objectCache.end()) {
        auto locked = it->second.lock(rt);
        if (!locked.isUndefined()) {
          return locked;
        }
      }
    }
    auto obj = jsi::Object(rt);
    for (const auto &kv : props_) {
      auto val = kv.second ? kv.second->toJSValue(rt) : jsi::Value::undefined();
      obj.setProperty(rt, cache->internPropName(rt, kv.first), std::move(val));
    }
    if (nativeState_) {
      obj.setNativeState(rt, nativeState_);
    }
    if (persistRemote_) {
      cache->objectCache.insert_or_assign(objectId_, jsi::WeakObject(rt, obj));
      cache->pruneIfNeeded(rt);
    }
    return obj;
  }

 private:
  uint64_t objectId_ = 0;
  std::vector<std::pair<std::string, std::shared_ptr<Serializable>>> props_;
  std::shared_ptr<jsi::NativeState> nativeState_;
  bool persistRemote_ = false;
};

/// Flat contiguous Frame-backed Serializable for plain JS data graphs (arrays, plain objects,
/// primitives, ArrayBuffers, TypedArrays) with per-runtime PropNameID caching, zero-copy
/// MutableBuffer backing, lazy copy-on-read HostObject for large plain objects (> kLazyObjectKeyThreshold keys),
/// and fallback to External Serializable nodes for non-plain leaves (worklets, host objects, etc.).
class FrameSerializable final : public Serializable,
                                public SizedSerializable,
                                public std::enable_shared_from_this<FrameSerializable> {
 public:
  FrameSerializable(
      ValueType type,
      std::shared_ptr<Frame> frame,
      std::vector<std::shared_ptr<Serializable>> externals)
      : Serializable(type), frame_(std::move(frame)), externals_(std::move(externals)) {}

  size_t byteSize() const noexcept override {
    size_t total = sizeof(FrameSerializable) + (frame_ ? frame_->byteSize() : 0) +
        externals_.capacity() * sizeof(std::shared_ptr<Serializable>);
    for (const auto &ext : externals_) {
      if (auto *s = dynamic_cast<const SizedSerializable *>(ext.get())) total += s->byteSize();
    }
    return total;
  }

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    if (!frame_ || frame_->nodes.empty()) return jsi::Value::undefined();
    auto cache = getSharedCacheForRuntime(rt);
    return materializeNode(rt, 0, *cache);
  }

 private:
  jsi::Value materializeNode(
      jsi::Runtime &rt,
      uint32_t idx,
      RuntimeMaterializationCache &cache) const {
    const auto &node = frame_->nodes[idx];
    switch (node.kind) {
      case NodeKind::Undefined:
        return jsi::Value::undefined();
      case NodeKind::Null:
        return jsi::Value::null();
      case NodeKind::Bool:
        return jsi::Value(node.extra != 0);
      case NodeKind::Number:
        return jsi::Value(node.number);
      case NodeKind::String:
        return jsi::String::createFromUtf8(
            rt,
            reinterpret_cast<const uint8_t *>(frame_->strings.data() + node.offset),
            node.length);
      case NodeKind::Array: {
        auto arr = jsi::Array(rt, node.length);
        for (uint32_t i = 0; i < node.length; ++i) {
          uint32_t childIdx = frame_->indices[node.offset + i];
          arr.setValueAtIndex(rt, i, materializeNode(rt, childIdx, cache));
        }
        return arr;
      }
      case NodeKind::Object: {
        if (node.length > kLazyObjectKeyThreshold) {
          auto self = shared_from_this();
          auto ho = std::make_shared<detail::LazyFrameObjectHostObject>(
              std::static_pointer_cast<const Frame>(frame_),
              idx,
              /*usesKeyTable=*/true,
              [self](jsi::Runtime &r, uint32_t childIdx) {
                auto cacheShared = getSharedCacheForRuntime(r);
                return self->materializeNode(r, childIdx, *cacheShared);
              });
          return jsi::Object::createFromHostObject(rt, std::move(ho));
        }
        auto obj = jsi::Object(rt);
        const char *strBase = frame_->strings.data();
        for (uint32_t i = 0; i < node.length; ++i) {
          uint32_t keyId = frame_->indices[node.offset + i * 2];
          uint32_t childIdx = frame_->indices[node.offset + i * 2 + 1];
          // Materialize child BEFORE interning PropNameID so nested objects cannot invalidate the reference.
          auto val = materializeNode(rt, childIdx, cache);
          const auto &kt = frame_->keyTable[keyId];
          auto propName = cache.internPropName(rt, strBase + kt.first, kt.second);
          obj.setProperty(rt, propName, std::move(val));
        }
        return obj;
      }
      case NodeKind::ArrayBuffer: {
        auto buf = frame_->buffers[node.offset];
        auto targetBuf = std::make_shared<OwnedMutableBuffer>(buf ? buf->bytes() : std::vector<uint8_t>{});
        return rt.createArrayBuffer(std::move(targetBuf));
      }
      case NodeKind::TypedArrayView: {
        uint32_t byteOffset = frame_->indices[node.length];
        uint32_t byteLength = frame_->indices[node.length + 1];
        auto buf = frame_->buffers[node.offset];
        auto targetBuf = std::make_shared<OwnedMutableBuffer>(buf ? buf->bytes() : std::vector<uint8_t>{});
        auto ab = rt.createArrayBuffer(std::move(targetBuf));
        const char *ctorName = detail::typedArrayCtorName(node.viewKind);
        auto viewCtor = rt.global().getPropertyAsFunction(rt, ctorName);
        if (node.viewKind == TypedArrayKind::DataView) {
          return viewCtor.callAsConstructor(
              rt, ab, static_cast<double>(byteOffset), static_cast<double>(byteLength));
        }
        size_t elemSize = detail::typedArrayElementSize(node.viewKind);
        return viewCtor.callAsConstructor(
            rt, ab, static_cast<double>(byteOffset), static_cast<double>(byteLength / elemSize));
      }
      case NodeKind::External: {
        if (node.offset < externals_.size() && externals_[node.offset]) {
          return externals_[node.offset]->toJSValue(rt);
        }
        return jsi::Value::undefined();
      }
      case NodeKind::Worklet:
      case NodeKind::SharedNumber:
        return jsi::Value::undefined();
    }
    return jsi::Value::undefined();
  }

  std::shared_ptr<Frame> frame_;
  std::vector<std::shared_ptr<Serializable>> externals_;
};

class MapSerializable final : public Serializable {
 public:
  MapSerializable(
      std::vector<std::shared_ptr<Serializable>> keys,
      std::vector<std::shared_ptr<Serializable>> vals)
      : Serializable(ValueType::MapType), keys_(std::move(keys)), vals_(std::move(vals)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto mapCtor = rt.global().getPropertyAsFunction(rt, "Map");
    auto mapObj = mapCtor.callAsConstructor(rt).asObject(rt);
    auto setFn = mapObj.getPropertyAsFunction(rt, "set");
    for (size_t i = 0; i < keys_.size(); ++i) {
      setFn.callWithThis(
          rt,
          mapObj,
          keys_[i] ? keys_[i]->toJSValue(rt) : jsi::Value::undefined(),
          vals_[i] ? vals_[i]->toJSValue(rt) : jsi::Value::undefined());
    }
    return mapObj;
  }

 private:
  std::vector<std::shared_ptr<Serializable>> keys_;
  std::vector<std::shared_ptr<Serializable>> vals_;
};

class SetSerializable final : public Serializable {
 public:
  explicit SetSerializable(std::vector<std::shared_ptr<Serializable>> vals)
      : Serializable(ValueType::SetType), vals_(std::move(vals)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto setCtor = rt.global().getPropertyAsFunction(rt, "Set");
    auto setObj = setCtor.callAsConstructor(rt).asObject(rt);
    auto addFn = setObj.getPropertyAsFunction(rt, "add");
    for (const auto &v : vals_) {
      addFn.callWithThis(rt, setObj, v ? v->toJSValue(rt) : jsi::Value::undefined());
    }
    return setObj;
  }

 private:
  std::vector<std::shared_ptr<Serializable>> vals_;
};

/// Babel-plugin worklet serializable with P4 (eager prepareJavaScript) + P5 (per-runtime WeakObject cache).
class BabelWorkletSerializable final : public Serializable,
                                       public std::enable_shared_from_this<BabelWorkletSerializable> {
 public:
  BabelWorkletSerializable(
      uint64_t workletId,
      uint64_t codeHash,
      std::string code,
      std::shared_ptr<Serializable> closure)
      : Serializable(ValueType::WorkletType),
        workletId_(workletId),
        codeHash_(codeHash),
        code_(std::move(code)),
        closure_(std::move(closure)) {}

  jsi::Value toJSValue(jsi::Runtime &rt) override {
    auto cache = getSharedCacheForRuntime(rt);
    auto it = cache->workletCache.find(workletId_);
    if (it != cache->workletCache.end()) {
      auto locked = it->second.lock(rt);
      if (!locked.isUndefined()) {
        return locked;
      }
    }

    auto codeFn = compileOrGetWorkletCode(rt, *cache, codeHash_, code_);
    bool hasClosure = (closure_ != nullptr);
    auto closureVal = hasClosure ? closure_->toJSValue(rt) : jsi::Value::undefined();

    constexpr uint64_t kBabelBinderHash = 0xBABE123456789ABDULL;
    static const std::string kBabelBinderCode =
        "(function(fn, closure, hash, hasClosure){ "
        "var ctx = { __closure: closure, _recur: null }; "
        "var f = function(){ return fn.apply(ctx, arguments); }; "
        "ctx._recur = f; "
        "f.__workletHash = hash; "
        "if (hasClosure) f.__closure = closure; "
        "return f; })";
    auto binder = compileOrGetWorkletCode(rt, *cache, kBabelBinderHash, kBabelBinderCode);
    auto bound = binder.call(rt, codeFn, closureVal, static_cast<double>(codeHash_), jsi::Value(hasClosure));
    if (bound.isObject()) {
      auto boundObj = bound.asObject(rt);
      auto brandHolder = jsi::Object(rt);
      brandHolder.setNativeState(
          rt, std::make_shared<BabelWorkletIdBrand>(workletId_, std::weak_ptr<Serializable>(shared_from_this())));
      boundObj.setProperty(rt, "__fcBrand", brandHolder);
      cache->workletCache.insert_or_assign(workletId_, jsi::WeakObject(rt, boundObj));
      cache->pruneIfNeeded(rt);
    }
    return bound;
  }

  static void clearCacheForRuntime(jsi::Runtime &rt);

 private:
  uint64_t workletId_;
  uint64_t codeHash_;
  std::string code_;
  std::shared_ptr<Serializable> closure_;
};

/// NativeState brand for WorkletRuntime JS wrapper objects.
class WorkletRuntimeJSBrand final : public jsi::NativeState {
 public:
  explicit WorkletRuntimeJSBrand(std::shared_ptr<WorkletRuntime> rt) : rt_(std::move(rt)) {}
  const std::shared_ptr<WorkletRuntime> &runtime() const noexcept { return rt_; }

 private:
  std::shared_ptr<WorkletRuntime> rt_;
};


} // namespace worklets
