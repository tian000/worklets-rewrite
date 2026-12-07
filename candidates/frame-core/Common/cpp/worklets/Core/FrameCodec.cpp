#include <worklets/Core/EngineInternal.h>

namespace worklets {

namespace {
Mutex gPerRtCacheMu;
std::unordered_map<jsi::Runtime *, std::shared_ptr<RuntimeMaterializationCache>> gPerRtCaches FC_GUARDED_BY(gPerRtCacheMu);
} // namespace

std::shared_ptr<RuntimeMaterializationCache> getSharedCacheForRuntime(jsi::Runtime &rt) {
  // Lock-free O(1) fast path: GuardedRuntime owns its RuntimeMaterializationCache directly.
  if (auto *grt = dynamic_cast<GuardedRuntime *>(&rt)) {
    return grt->materializationCache();
  }
  MutexLock lock(gPerRtCacheMu);
  auto &ptr = gPerRtCaches[&rt];
  if (!ptr) ptr = std::make_shared<RuntimeMaterializationCache>();
  return ptr;
}

void BabelWorkletSerializable::clearCacheForRuntime(jsi::Runtime &rt) {
  if (auto *grt = dynamic_cast<GuardedRuntime *>(&rt)) {
    if (auto c = grt->materializationCache()) {
      c->clear();
    }
    return;
  }
  std::shared_ptr<RuntimeMaterializationCache> removed;
  {
    MutexLock lock(gPerRtCacheMu);
    auto it = gPerRtCaches.find(&rt);
    if (it != gPerRtCaches.end()) {
      removed = std::move(it->second);
      gPerRtCaches.erase(it);
    }
  }
  if (removed) {
    removed->clear();
  }
}

void clearPerRuntimeCaches(jsi::Runtime &rt) {
  BabelWorkletSerializable::clearCacheForRuntime(rt);
}

std::shared_ptr<Serializable> FrameCoreEngine::encodeSerializable(
    jsi::Runtime &rt,
    const jsi::Value &val,
    int depth,
    bool persistRemote) {
  std::vector<jsi::Object> ancestors;
  return encodeSerializableImpl(rt, val, depth, ancestors, persistRemote);
}

std::shared_ptr<Serializable> FrameCoreEngine::encodeSerializableImpl(
    jsi::Runtime &rt,
    const jsi::Value &val,
    int depth,
    std::vector<jsi::Object> &ancestors,
    bool persistRemote,
    const std::string &path) {
  if (depth > 64) {
    throw jsi::JSError(rt, "[Worklets] Trying to convert a cyclic object");
  }
  if (val.isUndefined()) return Serializable::undefined();
  if (val.isNull()) return std::make_shared<PrimitiveSerializable>(Serializable::ValueType::NullType);
  if (val.isBool()) return std::make_shared<PrimitiveSerializable>(Serializable::ValueType::BooleanType, 0.0, val.getBool());
  if (val.isNumber()) return std::make_shared<PrimitiveSerializable>(Serializable::ValueType::NumberType, val.asNumber());
  if (val.isString()) return std::make_shared<PrimitiveSerializable>(Serializable::ValueType::StringType, 0.0, false, val.asString(rt).utf8(rt));
  if (val.isBigInt()) {
    auto str = val.asBigInt(rt).toString(rt).utf8(rt);
    return std::make_shared<PrimitiveSerializable>(Serializable::ValueType::BigIntType, 0.0, false, std::move(str));
  }
  if (val.isSymbol()) {
    return std::make_shared<PrimitiveSerializable>(
        Serializable::ValueType::StringType, 0.0, false, val.asSymbol(rt).toString(rt));
  }
  if (!val.isObject()) {
    return Serializable::undefined();
  }

  auto obj = val.asObject(rt);

  // Never recursively clone globalThis
  if (jsi::Object::strictEquals(rt, obj, rt.global())) {
    return Serializable::undefined();
  }

  // Fast O(1) C++ check for setSerializableMapping (no JS WeakMap.get call, P6)
  if (obj.hasNativeState<MappedSerializableBrand>(rt)) {
    if (auto mapped = obj.getNativeState<MappedSerializableBrand>(rt)->serializable()) {
      return mapped;
    }
  }

  // Reject weak serializable cache markers if passed directly as a value/serializable
  if (obj.hasNativeState<WeakSerializableBrand>(rt)) {
    throw jsi::JSError(rt, "[Worklets] Weak serializable marker cannot be used as a Serializable");
  }

  // Already a SerializableRef?
  if (obj.hasNativeState<SerializableBrand>(rt)) {
    return obj.getNativeState<SerializableBrand>(rt)->serializable();
  }

  // Synchronizable?
  if (obj.hasNativeState<SynchronizableBrand>(rt)) {
    auto cell = obj.getNativeState<SynchronizableBrand>(rt)->cell();
    return std::make_shared<SynchronizableSerializable>(std::move(cell), weak_from_this());
  }

  // Shareable (host or guest)?
  if (obj.hasNativeState<ShareableGuestBrand>(rt)) {
    auto cell = obj.getNativeState<ShareableGuestBrand>(rt)->cell();
    return std::make_shared<ShareableSerializable>(std::move(cell), weak_from_this());
  }
  if (obj.hasNativeState<ShareableHostBrand>(rt)) {
    if (auto cell = obj.getNativeState<ShareableHostBrand>(rt)->lock()) {
      return std::make_shared<ShareableSerializable>(std::move(cell), weak_from_this());
    }
  }

  // Already a RemoteFunction marker object (e.g. non-worklet function from UI/Worker forwarded via RN)?
  if (!obj.isFunction(rt) && obj.hasNativeState<RemoteFunctionBrand>(rt)) {
    auto brand = obj.getNativeState<RemoteFunctionBrand>(rt);
    auto weakSelf = weak_from_this();
    auto lookup = [weakSelf](uint64_t id) -> std::shared_ptr<jsi::Function> {
      auto s = weakSelf.lock();
      if (!s || id == 0) return nullptr;
      MutexLock lock(s->remoteFnMu_);
      auto it = s->remoteFunctions_.find(id);
      return it == s->remoteFunctions_.end() ? nullptr : it->second;
    };
    return std::make_shared<RemoteFunctionSerializable>(
        brand->token(), "", std::move(lookup), 0);
  }

  // HostObject (e.g. Nitro HybridObject)?
  // Note: LazyFrameObjectHostObject represents a plain JS object hydrated lazily; do not wrap it
  // as an opaque HostObjectSerializable — let it re-encode as a plain Frame/Object below.
  bool isLazyPlainObject = obj.isHostObject<detail::LazyFrameObjectHostObject>(rt);
  if (obj.isHostObject(rt) && !isLazyPlainObject) {
    return std::make_shared<HostObjectSerializable>(obj.getHostObject(rt));
  }

  // Function: Worklet, HostFunction, or RemoteFunction? (Cannot be Promise/Array/plain Object)
  if (obj.isFunction(rt)) {
    // O(1) fast path: already-encoded Babel worklet via __fcBrand plain-Object NativeState
    // (avoids calling setNativeState directly on a jsi::Function, which throws in Hermes).
    uint64_t existingWid = 0;
    std::shared_ptr<BabelWorkletIdBrand> existingBrand;
    {
      auto bVal = obj.getProperty(rt, "__fcBrand");
      if (bVal.isObject() && bVal.asObject(rt).hasNativeState<BabelWorkletIdBrand>(rt)) {
        existingBrand = bVal.asObject(rt).getNativeState<BabelWorkletIdBrand>(rt);
        if (auto hit = existingBrand->cached()) {
          return hit;
        }
        existingWid = existingBrand->id();
      }
    }
    if (obj.hasProperty(rt, "__workletHash")) {
      auto hashVal = obj.getProperty(rt, "__workletHash");
      if (hashVal.isNumber()) {
        if (obj.hasProperty(rt, "__pluginVersion")) {
          auto pvVal = obj.getProperty(rt, "__pluginVersion");
          if (pvVal.isString()) {
            auto pv = pvVal.asString(rt).utf8(rt);
            if (pv != "0.14.0" && pv != "0.14.0-frame-core.0") {
              throw jsi::JSError(
                  rt,
                  "[Worklets] Mismatch between JavaScript code version and Worklets Babel plugin version (0.14.0 vs. " +
                      pv + ")");
            }
          }
        }
        uint64_t codeHash = static_cast<uint64_t>(hashVal.asNumber());
        std::string code;
        if (obj.hasProperty(rt, "__initData")) {
          auto initVal = obj.getProperty(rt, "__initData");
          if (initVal.isObject()) {
            auto codeVal = initVal.asObject(rt).getProperty(rt, "code");
            if (codeVal.isString()) {
              code = codeVal.asString(rt).utf8(rt);
            }
          }
        }
        uint64_t remoteFnsBefore = 0;
        {
          MutexLock lock(remoteFnMu_);
          remoteFnsBefore = remoteFunctions_.size();
        }
        std::shared_ptr<Serializable> closureSer;
        if (obj.hasProperty(rt, "__closure")) {
          auto clVal = obj.getProperty(rt, "__closure");
          if (!clVal.isUndefined()) {
            closureSer = encodeSerializableImpl(rt, clVal, depth + 1, ancestors);
          }
        }
        bool registeredRemoteFn = false;
        {
          MutexLock lock(remoteFnMu_);
          registeredRemoteFn = (remoteFunctions_.size() > remoteFnsBefore);
        }
        uint64_t wid = existingWid != 0 ? existingWid : nextWorkletId();
        auto workletSer = std::make_shared<BabelWorkletSerializable>(wid, codeHash, std::move(code), std::move(closureSer));
        if (existingBrand) {
          if (registeredRemoteFn) {
            existingBrand->updateWeak(std::weak_ptr<Serializable>(workletSer));
          } else {
            existingBrand->updateStrong(workletSer);
          }
        } else {
          auto brandHolder = jsi::Object(rt);
          if (registeredRemoteFn) {
            brandHolder.setNativeState(rt, std::make_shared<BabelWorkletIdBrand>(wid, std::weak_ptr<Serializable>(workletSer)));
          } else {
            brandHolder.setNativeState(rt, std::make_shared<BabelWorkletIdBrand>(wid, std::shared_ptr<Serializable>(workletSer)));
          }
          obj.setProperty(rt, "__fcBrand", brandHolder);
        }
        return workletSer;
      }
    }
    if (obj.hasNativeState<RemoteFunctionBrand>(rt)) {
      auto brand = obj.getNativeState<RemoteFunctionBrand>(rt);
      std::string fnName;
      if (obj.hasProperty(rt, "name")) {
        auto n = obj.getProperty(rt, "name");
        if (n.isString()) fnName = n.asString(rt).utf8(rt);
      }
      auto weakSelf = weak_from_this();
      auto lookup = [weakSelf](uint64_t id) -> std::shared_ptr<jsi::Function> {
        auto s = weakSelf.lock();
        if (!s || id == 0) return nullptr;
        MutexLock lock(s->remoteFnMu_);
        auto it = s->remoteFunctions_.find(id);
        return it == s->remoteFunctions_.end() ? nullptr : it->second;
      };
      return std::make_shared<RemoteFunctionSerializable>(
          brand->token(), std::move(fnName), std::move(lookup), 1);
    }
    if (obj.asFunction(rt).isHostFunction(rt)) {
      std::string fnName;
      if (obj.hasProperty(rt, "name")) {
        auto n = obj.getProperty(rt, "name");
        if (n.isString()) fnName = n.asString(rt).utf8(rt);
      }
      return std::make_shared<HostFunctionSerializable>(std::move(fnName), obj.asFunction(rt).getHostFunction(rt));
    }
    std::string fnName;
    if (obj.hasProperty(rt, "name")) {
      auto n = obj.getProperty(rt, "name");
      if (n.isString()) fnName = n.asString(rt).utf8(rt);
    }
    auto rk = rt.global().getProperty(rt, "__RUNTIME_KIND");
    int32_t originKind = rk.isNumber() ? static_cast<int32_t>(rk.asNumber()) : 1;
    uint64_t handleId = (originKind == 1) ? registerRemoteFunction(rt, obj.asFunction(rt)) : 0;
    auto weakSelf = weak_from_this();
    auto token = std::make_shared<RemoteFunctionToken>(handleId, [weakSelf](uint64_t id) {
      if (auto s = weakSelf.lock()) s->scheduleReleaseRemoteFunction(id);
    });
    auto lookup = [weakSelf](uint64_t id) -> std::shared_ptr<jsi::Function> {
      auto s = weakSelf.lock();
      if (!s || id == 0) return nullptr;
      MutexLock lock(s->remoteFnMu_);
      auto it = s->remoteFunctions_.find(id);
      return it == s->remoteFunctions_.end() ? nullptr : it->second;
    };
    return std::make_shared<RemoteFunctionSerializable>(
        std::move(token), std::move(fnName), std::move(lookup), originKind);
  }

  // ArrayBuffer
  if (obj.isArrayBuffer(rt)) {
    auto ab = obj.getArrayBuffer(rt);
    size_t sz = ab.size(rt);
    std::vector<uint8_t> bytes(sz);
    if (sz > 0) std::memcpy(bytes.data(), ab.data(rt), sz);
    return std::make_shared<ArrayBufferSerializable>(std::move(bytes));
  }

  // TypedArray / DataView (preserving full buffer + byteOffset + byteLength for subranges)
  {
    TypedArrayKind viewKind = detail::detectTypedArrayKind(rt, obj);
    if (viewKind != TypedArrayKind::None) {
      auto bufVal = obj.getProperty(rt, "buffer");
      auto ab = bufVal.asObject(rt).getArrayBuffer(rt);
      size_t fullSize = ab.size(rt);
      size_t byteOffset = static_cast<size_t>(obj.getProperty(rt, "byteOffset").asNumber());
      size_t byteLength = static_cast<size_t>(obj.getProperty(rt, "byteLength").asNumber());
      std::vector<uint8_t> bytes(fullSize);
      if (fullSize > 0) {
        std::memcpy(bytes.data(), ab.data(rt), fullSize);
      }
      return std::make_shared<ArrayBufferViewSerializable>(viewKind, std::move(bytes), byteOffset, byteLength);
    }
  }

  // Cycle detection for container objects (Array, Map, Set, Plain Object)
  for (const auto &anc : ancestors) {
    if (jsi::Object::strictEquals(rt, anc, obj)) {
      throw jsi::JSError(rt, "[Worklets] Trying to convert a cyclic object");
    }
  }
  ancestors.push_back(jsi::Value(rt, obj).asObject(rt));
  struct AncestorPopGuard {
    std::vector<jsi::Object> &v;
    ~AncestorPopGuard() { v.pop_back(); }
  } popGuard{ancestors};

  // Helper: pack a plain Array or plain Object subtree into a single contiguous Frame
  // (zero per-node shared_ptr allocations, deduplicated keyTable -> PropNameIDs, single
  // stack-local Object/getPrototypeOf/prototype lookup for the whole subtree).
  auto packSubtreeToFrame = [&](bool rootIsArray, const jsi::Object &rootObj) -> std::shared_ptr<Serializable> {
    bool hasCustom = false;
    {
      MutexLock lock(customSerMu_);
      hasCustom = !customSerializables_.empty();
    }
    auto objCtor = rt.global().getPropertyAsObject(rt, "Object");
    auto getProto = objCtor.getPropertyAsFunction(rt, "getPrototypeOf");
    auto objProtoVal = objCtor.getProperty(rt, "prototype");
    bool hasObjProto = objProtoVal.isObject();

    auto frame = std::make_shared<Frame>();
    std::vector<std::shared_ptr<Serializable>> externals;
    std::unordered_map<std::string, uint32_t> keyMap;

    auto internKey = [&](const std::string &k) -> uint32_t {
      auto it = keyMap.find(k);
      if (it != keyMap.end()) return it->second;
      uint32_t id = static_cast<uint32_t>(frame->keyTable.size());
      uint32_t off = static_cast<uint32_t>(frame->strings.size());
      frame->strings.append(k);
      frame->keyTable.emplace_back(off, static_cast<uint32_t>(k.size()));
      keyMap.emplace(k, id);
      return id;
    };

    auto isPlainObj = [&](const jsi::Object &o) -> bool {
      if (!hasObjProto || o.hasNativeState(rt) || o.isHostObject(rt) || o.isFunction(rt) || o.isArray(rt) || o.isArrayBuffer(rt)) {
        return false;
      }
      auto pv = getProto.callWithThis(rt, objCtor, o);
      return pv.isObject() && jsi::Object::strictEquals(rt, pv.asObject(rt), objProtoVal.asObject(rt));
    };

    std::function<uint32_t(const jsi::Value &, int, const std::string &)> packVal;
    std::function<uint32_t(const jsi::Object &, bool, int, const std::string &)> packKnownObj;

    packKnownObj = [&](const jsi::Object &o, bool isArr, int d, const std::string &curPath) -> uint32_t {
      if (isArr) {
        auto arr = o.asArray(rt);
        uint32_t len = static_cast<uint32_t>(arr.size(rt));
        uint32_t nodeIdx = static_cast<uint32_t>(frame->nodes.size());
        frame->nodes.push_back(FrameNode{NodeKind::Array, TypedArrayKind::None, 0, len, 0, 0.0});
        std::vector<uint32_t> childIndices;
        childIndices.reserve(len);
        for (uint32_t i = 0; i < len; ++i) {
          childIndices.push_back(packVal(arr.getValueAtIndex(rt, i), d + 1, curPath));
        }
        uint32_t off = static_cast<uint32_t>(frame->indices.size());
        frame->indices.insert(frame->indices.end(), childIndices.begin(), childIndices.end());
        frame->nodes[nodeIdx].offset = off;
        return nodeIdx;
      }
      auto propNames = o.getPropertyNames(rt);
      uint32_t count = static_cast<uint32_t>(propNames.size(rt));
      uint32_t nodeIdx = static_cast<uint32_t>(frame->nodes.size());
      frame->nodes.push_back(FrameNode{NodeKind::Object, TypedArrayKind::None, 0, count, 0, 0.0});
      std::vector<uint32_t> kvIndices;
      kvIndices.reserve(count * 2);
      for (uint32_t i = 0; i < count; ++i) {
        auto keyStr = propNames.getValueAtIndex(rt, i).asString(rt);
        auto keyUtf8 = keyStr.utf8(rt);
        uint32_t keyId = internKey(keyUtf8);
        uint32_t childIdx = packVal(o.getProperty(rt, keyStr), d + 1, curPath);
        kvIndices.push_back(keyId);
        kvIndices.push_back(childIdx);
      }
      uint32_t off = static_cast<uint32_t>(frame->indices.size());
      frame->indices.insert(frame->indices.end(), kvIndices.begin(), kvIndices.end());
      frame->nodes[nodeIdx].offset = off;
      return nodeIdx;
    };

    packVal = [&](const jsi::Value &v, int d, const std::string &curPath) -> uint32_t {
      uint32_t nodeIdx = static_cast<uint32_t>(frame->nodes.size());
      if (v.isUndefined()) {
        frame->nodes.push_back(FrameNode{NodeKind::Undefined});
        return nodeIdx;
      }
      if (v.isNull()) {
        frame->nodes.push_back(FrameNode{NodeKind::Null});
        return nodeIdx;
      }
      if (v.isBool()) {
        frame->nodes.push_back(FrameNode{NodeKind::Bool, TypedArrayKind::None, 0, 0, v.getBool() ? 1u : 0u, 0.0});
        return nodeIdx;
      }
      if (v.isNumber()) {
        frame->nodes.push_back(FrameNode{NodeKind::Number, TypedArrayKind::None, 0, 0, 0, v.asNumber()});
        return nodeIdx;
      }
      if (v.isString()) {
        auto s = v.asString(rt).utf8(rt);
        uint32_t off = static_cast<uint32_t>(frame->strings.size());
        frame->strings.append(s);
        frame->nodes.push_back(FrameNode{NodeKind::String, TypedArrayKind::None, off, static_cast<uint32_t>(s.size()), 0, 0.0});
        return nodeIdx;
      }
      if (v.isObject()) {
        auto childObj = v.asObject(rt);
        bool childIsArr = childObj.isArray(rt);
        if (childIsArr || (!hasCustom && isPlainObj(childObj))) {
          if (d > 64) {
            throw jsi::JSError(rt, "[Worklets] Serializable object exceeds maximum nesting depth");
          }
          for (const auto &anc : ancestors) {
            if (jsi::Object::strictEquals(rt, anc, childObj)) {
              throw jsi::JSError(rt, "[Worklets] Trying to convert a cyclic object");
            }
          }
          ancestors.push_back(jsi::Value(rt, childObj).asObject(rt));
          struct PopGuard {
            std::vector<jsi::Object> &v;
            ~PopGuard() { v.pop_back(); }
          } popGuard{ancestors};
          return packKnownObj(childObj, childIsArr, d, curPath);
        }
        if (childObj.isArrayBuffer(rt)) {
          auto ab = childObj.getArrayBuffer(rt);
          size_t sz = ab.size(rt);
          std::vector<uint8_t> raw(sz);
          if (sz > 0) {
            std::memcpy(raw.data(), ab.data(rt), sz);
          }
          uint32_t bufIdx = static_cast<uint32_t>(frame->buffers.size());
          frame->buffers.push_back(std::make_shared<OwnedMutableBuffer>(std::move(raw)));
          frame->nodes.push_back(FrameNode{NodeKind::ArrayBuffer, TypedArrayKind::None, bufIdx, static_cast<uint32_t>(sz), 0, 0.0});
          return nodeIdx;
        }
      }
      auto extSer = encodeSerializableImpl(rt, v, d, ancestors, false, curPath);
      uint32_t extIdx = static_cast<uint32_t>(externals.size());
      externals.push_back(std::move(extSer));
      frame->nodes.push_back(FrameNode{NodeKind::External, TypedArrayKind::None, extIdx, 0, 0, 0.0});
      return nodeIdx;
    };

    packKnownObj(rootObj, rootIsArray, depth, path);
    return std::make_shared<FrameSerializable>(
        rootIsArray ? Serializable::ValueType::ArrayType : Serializable::ValueType::ObjectType,
        std::move(frame),
        std::move(externals));
  };

  // Arrays: pack into one flat Frame.
  if (obj.isArray(rt)) {
    return packSubtreeToFrame(/*rootIsArray=*/true, obj);
  }

  // Lazy plain object (hydrated via LazyFrameObjectHostObject) -> pack into one flat Frame.
  if (isLazyPlainObject) {
    return packSubtreeToFrame(/*rootIsArray=*/false, obj);
  }

  // Fast check: if this is a plain Object ({}) with no NativeState, skip Promise/Map/Set/Error/RegExp.
  auto objCtor = rt.global().getPropertyAsObject(rt, "Object");
  auto getProto = objCtor.getPropertyAsFunction(rt, "getPrototypeOf");
  auto objProto = objCtor.getProperty(rt, "prototype");
  auto protoVal = getProto.callWithThis(rt, objCtor, obj);
  bool isPlainObjectProto = protoVal.isObject() && objProto.isObject() &&
      jsi::Object::strictEquals(rt, protoVal.asObject(rt), objProto.asObject(rt));

  if (isPlainObjectProto && !persistRemote && !obj.hasNativeState(rt)) {
    bool hasCustom = false;
    {
      MutexLock lock(customSerMu_);
      hasCustom = !customSerializables_.empty();
    }
    if (!hasCustom) {
      return packSubtreeToFrame(/*rootIsArray=*/false, obj);
    }
  }

  // Non-plain object checks: Promise (unsupported), Map, Set, Error, RegExp
  if (!isPlainObjectProto) {
    {
      auto pCtor = rt.global().getProperty(rt, "Promise");
      if (pCtor.isObject() && pCtor.asObject(rt).isFunction(rt) && obj.instanceOf(rt, pCtor.asObject(rt).asFunction(rt))) {
        throw jsi::JSError(rt, "[Worklets] Trying to serialize a Promise, which is not supported");
      }
    }
    // Map
    {
      auto mapCtor = rt.global().getProperty(rt, "Map");
      if (mapCtor.isObject() && mapCtor.asObject(rt).isFunction(rt) && obj.instanceOf(rt, mapCtor.asObject(rt).asFunction(rt))) {
        std::vector<std::shared_ptr<Serializable>> keys, vals;
        auto forEach = obj.getPropertyAsFunction(rt, "forEach");
        size_t idx = 0;
        auto cb = jsi::Function::createFromHostFunction(
            rt,
            jsi::PropNameID::forAscii(rt, "cb"),
            2,
            [this, &keys, &vals, depth, &ancestors, &path, &idx](jsi::Runtime &r, const jsi::Value &, const jsi::Value *a, size_t c) {
              if (c >= 2) {
                std::string valPath = path + ".values()[" + std::to_string(idx) + "]";
                std::string keyPath = path + ".keys()[" + std::to_string(idx) + "]";
                ++idx;
                vals.push_back(encodeSerializableImpl(r, a[0], depth + 1, ancestors, false, valPath));
                keys.push_back(encodeSerializableImpl(r, a[1], depth + 1, ancestors, false, keyPath));
              }
              return jsi::Value::undefined();
            });
        forEach.callWithThis(rt, obj, cb);
        return std::make_shared<MapSerializable>(std::move(keys), std::move(vals));
      }
    }

    // Set
    {
      auto setCtor = rt.global().getProperty(rt, "Set");
      if (setCtor.isObject() && setCtor.asObject(rt).isFunction(rt) && obj.instanceOf(rt, setCtor.asObject(rt).asFunction(rt))) {
        std::vector<std::shared_ptr<Serializable>> vals;
        auto forEach = obj.getPropertyAsFunction(rt, "forEach");
        auto cb = jsi::Function::createFromHostFunction(
            rt,
            jsi::PropNameID::forAscii(rt, "cb"),
            1,
            [this, &vals, depth, &ancestors](jsi::Runtime &r, const jsi::Value &, const jsi::Value *a, size_t c) {
              if (c >= 1) {
                vals.push_back(encodeSerializableImpl(r, a[0], depth + 1, ancestors));
              }
              return jsi::Value::undefined();
            });
        forEach.callWithThis(rt, obj, cb);
        return std::make_shared<SetSerializable>(std::move(vals));
      }
    }

    // Error
    {
      auto errCtor = rt.global().getProperty(rt, "Error");
      if (errCtor.isObject() && errCtor.asObject(rt).isFunction(rt) && obj.instanceOf(rt, errCtor.asObject(rt).asFunction(rt))) {
        std::string name = "Error";
        std::string msg;
        std::string stk;
        if (obj.hasProperty(rt, "name")) {
          auto n = obj.getProperty(rt, "name");
          if (n.isString()) name = n.asString(rt).utf8(rt);
        }
        if (obj.hasProperty(rt, "message")) {
          auto m = obj.getProperty(rt, "message");
          if (m.isString()) msg = m.asString(rt).utf8(rt);
        }
        if (obj.hasProperty(rt, "stack")) {
          auto s = obj.getProperty(rt, "stack");
          if (s.isString()) stk = s.asString(rt).utf8(rt);
        }
        return std::make_shared<ErrorSerializable>(std::move(name), std::move(msg), std::move(stk));
      }
    }

    // RegExp
    {
      auto reCtor = rt.global().getProperty(rt, "RegExp");
      if (reCtor.isObject() && reCtor.asObject(rt).isFunction(rt) && obj.instanceOf(rt, reCtor.asObject(rt).asFunction(rt))) {
        std::string pat = obj.getProperty(rt, "source").asString(rt).utf8(rt);
        std::string fl = obj.getProperty(rt, "flags").asString(rt).utf8(rt);
        return std::make_shared<RegExpSerializable>(std::move(pat), std::move(fl));
      }
    }
  }

  // Custom Serializable check (registerCustomSerializable)
  {
    std::vector<CustomSerializableEntry> entries;
    {
      MutexLock lock(customSerMu_);
      entries = customSerializables_;
    }
    for (const auto &entry : entries) {
      if (!entry.determine || !entry.pack) continue;
      try {
        auto detFn = entry.determine->toJSValue(rt);
        if (detFn.isObject() && detFn.asObject(rt).isFunction(rt)) {
          auto matched = detFn.asObject(rt).asFunction(rt).call(rt, obj);
          if (matched.isBool() && matched.getBool()) {
            auto packFn = entry.pack->toJSValue(rt);
            if (packFn.isObject() && packFn.asObject(rt).isFunction(rt)) {
              auto packed = packFn.asObject(rt).asFunction(rt).call(rt, obj);
              auto packedSer = encodeSerializableImpl(rt, packed, depth + 1, ancestors);
              return std::make_shared<CustomSerializableObj>(std::move(packedSer), entry.unpack);
            }
          }
        }
      } catch (...) {
      }
    }
  }

  // TurboModuleLike & unsupported prototype check (Proxy / non-plain class instances)
  if (!isPlainObjectProto) {
    if (protoVal.isObject() && protoVal.asObject(rt).isHostObject(rt)) {
      auto protoHO = protoVal.asObject(rt).getHostObject(rt);
      auto ownNames = obj.getPropertyNames(rt);
      size_t n = ownNames.size(rt);
      std::vector<std::pair<std::string, std::shared_ptr<Serializable>>> ownProps;
      ownProps.reserve(n);
      for (size_t i = 0; i < n; ++i) {
        auto keyStr = ownNames.getValueAtIndex(rt, i).asString(rt);
        auto keyUtf8 = keyStr.utf8(rt);
        ownProps.emplace_back(
            keyUtf8,
            encodeSerializableImpl(rt, obj.getProperty(rt, keyStr), depth + 1, ancestors, false, path + "[\"" + keyUtf8 + "\"]"));
      }
      return std::make_shared<TurboModuleLikeSerializable>(std::move(ownProps), std::move(protoHO));
    }
    if (!obj.hasNativeState(rt)) {
      bool isDate = false;
      auto dateCtor = rt.global().getProperty(rt, "Date");
      if (dateCtor.isObject() && dateCtor.asObject(rt).isFunction(rt) &&
          obj.instanceOf(rt, dateCtor.asObject(rt).asFunction(rt))) {
        isDate = true;
      }
      if (!isDate) {
        std::string typeName = "Object";
        if (protoVal.isNull()) {
          typeName = "Proxy";
        } else if (protoVal.isObject()) {
          auto ctorVal = protoVal.asObject(rt).getProperty(rt, "constructor");
          if (ctorVal.isObject()) {
            auto nameVal = ctorVal.asObject(rt).getProperty(rt, "name");
            if (nameVal.isString() && !nameVal.asString(rt).utf8(rt).empty()) {
              typeName = nameVal.asString(rt).utf8(rt);
            }
          }
        }
        std::string msg = "[Worklets] Cannot copy value of type `" + typeName + "`.";
        if (!path.empty()) {
          msg += " It was located at `" + path + "`.";
        }
        throw jsi::JSError(rt, msg);
      }
    }
  }

  // Plain object with persistRemote or external NativeState (e.g. Fabric ShadowNodeWrapper)
  std::shared_ptr<jsi::NativeState> nativeState;
  if (obj.hasNativeState(rt)) {
    nativeState = obj.getNativeState(rt);
  }
  auto propNames = obj.getPropertyNames(rt);
  size_t count = propNames.size(rt);
  std::vector<std::pair<std::string, std::shared_ptr<Serializable>>> props;
  props.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    auto keyStr = propNames.getValueAtIndex(rt, i).asString(rt);
    auto keyUtf8 = keyStr.utf8(rt);
    props.emplace_back(
        keyUtf8,
        encodeSerializableImpl(rt, obj.getProperty(rt, keyStr), depth + 1, ancestors, false, path + "[\"" + keyUtf8 + "\"]"));
  }
  return std::make_shared<ObjectSerializable>(std::move(props), std::move(nativeState), persistRemote);
}

jsi::Object FrameCoreEngine::wrapSerializableRef(jsi::Runtime &rt, std::shared_ptr<Serializable> s) {
  size_t extBytes = 0;
  if (auto *sized = dynamic_cast<const SizedSerializable *>(s.get())) {
    extBytes = sized->byteSize();
  }
  auto obj = jsi::Object(rt);
  obj.setNativeState(rt, std::make_shared<SerializableBrand>(std::move(s)));
  obj.setProperty(rt, "__serializableRef", jsi::Value(true));
  if (extBytes > 0) {
    obj.setExternalMemoryPressure(rt, extBytes);
  }
  return obj;
}


} // namespace worklets
