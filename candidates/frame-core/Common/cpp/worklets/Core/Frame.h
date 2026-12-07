#pragma once

#include <jsi/jsi.h>
#include <worklets/Core/ThreadSafety.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace worklets {

struct Frame;
struct RuntimeMaterializationCache;

/// Explicit named caps (TigerStyle).
constexpr uint32_t kLazyObjectKeyThreshold = 32;
constexpr size_t kPropNameCacheMaxEntries = 4096;
constexpr size_t kCachePruneInterval = 256;
constexpr int32_t kMaxFrameEncodeDepth = 128;

/// Lock-free O(1) lookup for GuardedRuntime (defined in FrameCodec.cpp; mutex fallback for RN runtime).
std::shared_ptr<RuntimeMaterializationCache> getSharedCacheForRuntime(facebook::jsi::Runtime &rt);

/// Zero-copy MutableBuffer backing for ArrayBuffer / TypedArrayView transfers.
/// First materialization claims the buffer with zero memcpy; any subsequent materialization
/// of the same Frame clones the bytes to preserve strict cross-runtime isolation.
class OwnedMutableBuffer final : public facebook::jsi::MutableBuffer {
 public:
  explicit OwnedMutableBuffer(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {}

  size_t size() const override { return bytes_.size(); }
  uint8_t *data() override { return bytes_.data(); }
  const std::vector<uint8_t> &bytes() const noexcept { return bytes_; }

  bool claim() noexcept {
    bool expected = false;
    return claimed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
  }

 private:
  std::vector<uint8_t> bytes_;
  std::atomic<bool> claimed_{false};
};

/// Atomic shared number cell (host-jsi makeSharedNumber / primitive shared value fast path).
class SharedNumberCell final {
 public:
  explicit SharedNumberCell(double initial) noexcept : value_(initial) {}
  double get() const noexcept { return value_.load(std::memory_order_acquire); }
  void set(double v) noexcept { value_.store(v, std::memory_order_release); }

 private:
  std::atomic<double> value_;
};

/// Immutable worklet record shared across runtimes (P4 & P5).
/// Identified by a unique id (for per-runtime weak materialization cache) and
/// codeHash (for per-runtime compiled code cache).
struct WorkletRecord {
  uint64_t id = 0;
  uint64_t codeHash = 0;
  std::string code;
  std::shared_ptr<Frame> captures;
};

/// NativeState brand attached to JS worklet objects (unforgeable from JS, P3).
class WorkletBrand final : public facebook::jsi::NativeState {
 public:
  explicit WorkletBrand(std::shared_ptr<WorkletRecord> record) : record_(std::move(record)) {}
  const std::shared_ptr<WorkletRecord> &record() const noexcept { return record_; }

 private:
  std::shared_ptr<WorkletRecord> record_;
};

/// HostObject exposing { get(), set(v) } over an atomic SharedNumberCell.
class SharedNumberHostObject final : public facebook::jsi::HostObject {
 public:
  explicit SharedNumberHostObject(std::shared_ptr<SharedNumberCell> cell) : cell_(std::move(cell)) {}

  const std::shared_ptr<SharedNumberCell> &cell() const noexcept { return cell_; }

  facebook::jsi::Value get(facebook::jsi::Runtime &rt, const facebook::jsi::PropNameID &name) override {
    auto prop = name.utf8(rt);
    if (prop == "get") {
      auto cell = cell_;
      return facebook::jsi::Function::createFromHostFunction(
          rt,
          facebook::jsi::PropNameID::forAscii(rt, "get"),
          0,
          [cell](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *, size_t) {
            return facebook::jsi::Value(cell->get());
          });
    }
    if (prop == "set") {
      auto cell = cell_;
      return facebook::jsi::Function::createFromHostFunction(
          rt,
          facebook::jsi::PropNameID::forAscii(rt, "set"),
          1,
          [cell](facebook::jsi::Runtime &, const facebook::jsi::Value &, const facebook::jsi::Value *args, size_t count) {
            if (count > 0 && args[0].isNumber()) {
              cell->set(args[0].asNumber());
            }
            return facebook::jsi::Value::undefined();
          });
    }
    return facebook::jsi::Value::undefined();
  }

  std::vector<facebook::jsi::PropNameID> getPropertyNames(facebook::jsi::Runtime &rt) override {
    std::vector<facebook::jsi::PropNameID> names;
    names.push_back(facebook::jsi::PropNameID::forAscii(rt, "get"));
    names.push_back(facebook::jsi::PropNameID::forAscii(rt, "set"));
    return names;
  }

 private:
  std::shared_ptr<SharedNumberCell> cell_;
};

enum class TypedArrayKind : uint8_t {
  None = 0,
  Int8Array,
  Uint8Array,
  Uint8ClampedArray,
  Int16Array,
  Uint16Array,
  Int32Array,
  Uint32Array,
  Float32Array,
  Float64Array,
  BigInt64Array,
  BigUint64Array,
  DataView,
};

enum class NodeKind : uint8_t {
  Undefined = 0,
  Null,
  Bool,
  Number,
  String,
  Object,
  Array,
  ArrayBuffer,
  TypedArrayView,
  Worklet,
  SharedNumber,
  External,
};

struct FrameNode {
  NodeKind kind = NodeKind::Undefined;
  TypedArrayKind viewKind = TypedArrayKind::None;
  uint32_t offset = 0;
  uint32_t length = 0;
  uint32_t extra = 0;
  double number = 0.0;
};

/// Single immutable contiguous encoded frame per crossing (P6).
/// Built by one native graph walk over JSI from the source runtime.
struct Frame {
  bool isInline = false;
  NodeKind inlineKind = NodeKind::Undefined;
  double inlineNumber = 0.0;

  std::vector<FrameNode> nodes;
  std::string strings;
  /// Deduplicated object property keys: each entry is (offset, length) into `strings`.
  std::vector<std::pair<uint32_t, uint32_t>> keyTable;
  std::vector<uint8_t> bytes;
  /// Zero-copy MutableBuffer entries referenced by ArrayBuffer / TypedArrayView nodes.
  std::vector<std::shared_ptr<OwnedMutableBuffer>> buffers;
  std::vector<uint32_t> indices;
  std::vector<std::shared_ptr<WorkletRecord>> worklets;
  std::vector<std::shared_ptr<SharedNumberCell>> sharedNumbers;

  size_t byteSize() const noexcept {
    size_t total = sizeof(Frame);
    total += nodes.capacity() * sizeof(FrameNode);
    total += strings.capacity();
    total += keyTable.capacity() * sizeof(std::pair<uint32_t, uint32_t>);
    total += bytes.capacity();
    for (const auto &b : buffers) {
      if (b) total += sizeof(OwnedMutableBuffer) + b->size();
    }
    total += indices.capacity() * sizeof(uint32_t);
    total += worklets.capacity() * sizeof(std::shared_ptr<WorkletRecord>);
    total += sharedNumbers.capacity() * sizeof(std::shared_ptr<SharedNumberCell>);
    return total;
  }

  static std::shared_ptr<Frame> makeUndefined() {
    auto f = std::make_shared<Frame>();
    f->isInline = true;
    f->inlineKind = NodeKind::Undefined;
    return f;
  }

  static std::shared_ptr<Frame> makeNumber(double n) {
    auto f = std::make_shared<Frame>();
    f->isInline = true;
    f->inlineKind = NodeKind::Number;
    f->inlineNumber = n;
    return f;
  }
};

struct TransparentStringHash {
  using is_transparent = void;
  size_t operator()(std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
  size_t operator()(const std::string &s) const noexcept { return std::hash<std::string_view>{}(s); }
  size_t operator()(const char *s) const noexcept { return std::hash<std::string_view>{}(s); }
};

/// Per-runtime caches for compiled worklet code (P4, strong per codeHash),
/// PropNameID interning (cleared before runtime destruction), and
/// materialized worklet/object instances (P5, weak).
struct RuntimeMaterializationCache {
  std::unordered_map<uint64_t, std::shared_ptr<facebook::jsi::Function>> codeCache;
  std::unordered_map<uint64_t, facebook::jsi::WeakObject> workletCache;
  std::unordered_map<uint64_t, facebook::jsi::WeakObject> objectCache;
  std::unordered_map<std::string, facebook::jsi::PropNameID, TransparentStringHash, std::equal_to<>> propNameCache;
  // Cached built-in handles for fast plain-object prototype check (avoids global lookups per node).
  std::optional<facebook::jsi::Object> objectCtor;
  std::optional<facebook::jsi::Function> getPrototypeOfFn;
  std::optional<facebook::jsi::Object> objectProto;
  size_t insertsSincePrune = 0;

  /// Returns jsi::PropNameID by value so rehash/eviction of propNameCache can never
  /// invalidate a caller's reference during recursive hydration.
  facebook::jsi::PropNameID internPropName(
      facebook::jsi::Runtime &rt,
      const char *data,
      size_t len) {
    std::string_view sv(data, len);
    auto it = propNameCache.find(sv);
    if (it != propNameCache.end()) {
      return facebook::jsi::PropNameID(rt, it->second);
    }
    if (propNameCache.size() >= kPropNameCacheMaxEntries) {
      propNameCache.clear();
    }
    auto id = facebook::jsi::PropNameID::forUtf8(
        rt, reinterpret_cast<const uint8_t *>(data), len);
    auto &inserted = propNameCache.emplace(std::string(data, len), std::move(id)).first->second;
    return facebook::jsi::PropNameID(rt, inserted);
  }

  facebook::jsi::PropNameID internPropName(
      facebook::jsi::Runtime &rt,
      const std::string &key) {
    return internPropName(rt, key.data(), key.size());
  }

  void ensureObjectBuiltins(facebook::jsi::Runtime &rt) {
    if (objectCtor.has_value()) return;
    auto ctor = rt.global().getPropertyAsObject(rt, "Object");
    auto getProto = ctor.getPropertyAsFunction(rt, "getPrototypeOf");
    auto protoVal = ctor.getProperty(rt, "prototype");
    objectCtor.emplace(std::move(ctor));
    getPrototypeOfFn.emplace(std::move(getProto));
    if (protoVal.isObject()) {
      objectProto.emplace(protoVal.asObject(rt));
    }
  }

  void clear() {
    codeCache.clear();
    workletCache.clear();
    objectCache.clear();
    propNameCache.clear();
    objectCtor.reset();
    getPrototypeOfFn.reset();
    objectProto.reset();
  }

  void pruneIfNeeded(facebook::jsi::Runtime &rt) {
    if (++insertsSincePrune < kCachePruneInterval) return;
    insertsSincePrune = 0;
    for (auto it = workletCache.begin(); it != workletCache.end();) {
      if (it->second.lock(rt).isUndefined()) {
        it = workletCache.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = objectCache.begin(); it != objectCache.end();) {
      if (it->second.lock(rt).isUndefined()) {
        it = objectCache.erase(it);
      } else {
        ++it;
      }
    }
  }
};

inline uint64_t hashString64(const std::string &s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  return h;
}

inline uint64_t nextWorkletId() noexcept {
  static std::atomic<uint64_t> counter{1};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

/// Compile worklet code once per runtime using prepareJavaScript + evaluatePreparedJavaScript (P4).
/// Cached strongly per codeHash (cleared before runtime destruction) so virtualized unmount + GC
/// never forces UI-thread re-compilation.
inline facebook::jsi::Function compileOrGetWorkletCode(
    facebook::jsi::Runtime &rt,
    RuntimeMaterializationCache &cache,
    uint64_t codeHash,
    const std::string &code) {
  auto it = cache.codeCache.find(codeHash);
  if (it != cache.codeCache.end() && it->second) {
    return facebook::jsi::Value(rt, *it->second).asObject(rt).asFunction(rt);
  }

  auto buf = std::make_shared<facebook::jsi::StringBuffer>(code);
  auto prepared = rt.prepareJavaScript(buf, "worklet.js");
  auto val = rt.evaluatePreparedJavaScript(prepared);
  if (!val.isObject() || !val.asObject(rt).isFunction(rt)) {
    throw facebook::jsi::JSError(rt, "[worklets] Worklet code did not evaluate to a function");
  }
  auto fn = std::make_shared<facebook::jsi::Function>(val.asObject(rt).asFunction(rt));
  cache.codeCache.insert_or_assign(codeHash, fn);
  return facebook::jsi::Value(rt, *fn).asObject(rt).asFunction(rt);
}

namespace detail {

inline TypedArrayKind detectTypedArrayKind(facebook::jsi::Runtime &rt, const facebook::jsi::Object &obj) {
  if (!obj.hasProperty(rt, "buffer") || !obj.hasProperty(rt, "byteOffset") || !obj.hasProperty(rt, "byteLength")) {
    return TypedArrayKind::None;
  }
  auto ctorVal = obj.getProperty(rt, "constructor");
  if (!ctorVal.isObject()) return TypedArrayKind::None;
  auto nameVal = ctorVal.asObject(rt).getProperty(rt, "name");
  if (!nameVal.isString()) return TypedArrayKind::None;
  auto name = nameVal.asString(rt).utf8(rt);
  if (name == "Uint8Array") return TypedArrayKind::Uint8Array;
  if (name == "Int8Array") return TypedArrayKind::Int8Array;
  if (name == "Uint8ClampedArray") return TypedArrayKind::Uint8ClampedArray;
  if (name == "Int16Array") return TypedArrayKind::Int16Array;
  if (name == "Uint16Array") return TypedArrayKind::Uint16Array;
  if (name == "Int32Array") return TypedArrayKind::Int32Array;
  if (name == "Uint32Array") return TypedArrayKind::Uint32Array;
  if (name == "Float32Array") return TypedArrayKind::Float32Array;
  if (name == "Float64Array") return TypedArrayKind::Float64Array;
  if (name == "BigInt64Array") return TypedArrayKind::BigInt64Array;
  if (name == "BigUint64Array") return TypedArrayKind::BigUint64Array;
  if (name == "DataView") return TypedArrayKind::DataView;
  return TypedArrayKind::None;
}

inline const char *typedArrayCtorName(TypedArrayKind k) noexcept {
  switch (k) {
    case TypedArrayKind::Int8Array: return "Int8Array";
    case TypedArrayKind::Uint8Array: return "Uint8Array";
    case TypedArrayKind::Uint8ClampedArray: return "Uint8ClampedArray";
    case TypedArrayKind::Int16Array: return "Int16Array";
    case TypedArrayKind::Uint16Array: return "Uint16Array";
    case TypedArrayKind::Int32Array: return "Int32Array";
    case TypedArrayKind::Uint32Array: return "Uint32Array";
    case TypedArrayKind::Float32Array: return "Float32Array";
    case TypedArrayKind::Float64Array: return "Float64Array";
    case TypedArrayKind::BigInt64Array: return "BigInt64Array";
    case TypedArrayKind::BigUint64Array: return "BigUint64Array";
    case TypedArrayKind::DataView: return "DataView";
    case TypedArrayKind::None: return "";
  }
  return "";
}

inline size_t typedArrayElementSize(TypedArrayKind k) noexcept {
  switch (k) {
    case TypedArrayKind::Int8Array:
    case TypedArrayKind::Uint8Array:
    case TypedArrayKind::Uint8ClampedArray:
    case TypedArrayKind::DataView: return 1;
    case TypedArrayKind::Int16Array:
    case TypedArrayKind::Uint16Array: return 2;
    case TypedArrayKind::Int32Array:
    case TypedArrayKind::Uint32Array:
    case TypedArrayKind::Float32Array: return 4;
    case TypedArrayKind::Float64Array:
    case TypedArrayKind::BigInt64Array:
    case TypedArrayKind::BigUint64Array: return 8;
    case TypedArrayKind::None: return 1;
  }
  return 1;
}

using BufferDedupTable = std::vector<std::pair<facebook::jsi::Object, std::shared_ptr<OwnedMutableBuffer>>>;
using DecodedBufferTable = std::unordered_map<const OwnedMutableBuffer *, facebook::jsi::Object>;

class FrameEncoder {
 public:
  explicit FrameEncoder(Frame &frame, BufferDedupTable *sharedBuffers = nullptr)
      : frame_(frame), sharedBuffers_(sharedBuffers) {}

  uint32_t internString(const std::string &s) {
    auto it = stringTable_.find(s);
    if (it != stringTable_.end()) return it->second;
    uint32_t nodeIdx = static_cast<uint32_t>(frame_.nodes.size());
    FrameNode n;
    n.kind = NodeKind::String;
    n.offset = static_cast<uint32_t>(frame_.strings.size());
    n.length = static_cast<uint32_t>(s.size());
    frame_.strings.append(s);
    frame_.nodes.push_back(n);
    stringTable_.emplace(s, nodeIdx);
    return nodeIdx;
  }

  uint32_t encode(facebook::jsi::Runtime &rt, const facebook::jsi::Value &val, int32_t depth = 0) {
    if (depth > kMaxFrameEncodeDepth) {
      throw facebook::jsi::JSError(rt, "[worklets] Value graph exceeds maximum nesting depth");
    }
    if (val.isUndefined()) {
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      frame_.nodes.push_back(FrameNode{NodeKind::Undefined});
      return idx;
    }
    if (val.isNull()) {
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      frame_.nodes.push_back(FrameNode{NodeKind::Null});
      return idx;
    }
    if (val.isBool()) {
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      FrameNode n;
      n.kind = NodeKind::Bool;
      n.number = val.getBool() ? 1.0 : 0.0;
      frame_.nodes.push_back(n);
      return idx;
    }
    if (val.isNumber()) {
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      FrameNode n;
      n.kind = NodeKind::Number;
      n.number = val.asNumber();
      frame_.nodes.push_back(n);
      return idx;
    }
    if (val.isString()) {
      auto s = val.asString(rt).utf8(rt);
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      FrameNode n;
      n.kind = NodeKind::String;
      n.offset = static_cast<uint32_t>(frame_.strings.size());
      n.length = static_cast<uint32_t>(s.size());
      frame_.strings.append(s);
      frame_.nodes.push_back(n);
      return idx;
    }
    if (!val.isObject()) {
      throw facebook::jsi::JSError(rt, "[worklets] Non-cloneable value (Symbol/BigInt)");
    }

    auto obj = val.asObject(rt);

    if (obj.hasNativeState<WorkletBrand>(rt)) {
      auto brand = obj.getNativeState<WorkletBrand>(rt);
      uint32_t handleIdx = static_cast<uint32_t>(frame_.worklets.size());
      frame_.worklets.push_back(brand->record());
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      FrameNode n;
      n.kind = NodeKind::Worklet;
      n.offset = handleIdx;
      frame_.nodes.push_back(n);
      return idx;
    }

    if (obj.isHostObject<SharedNumberHostObject>(rt)) {
      auto ho = obj.getHostObject<SharedNumberHostObject>(rt);
      uint32_t handleIdx = static_cast<uint32_t>(frame_.sharedNumbers.size());
      frame_.sharedNumbers.push_back(ho->cell());
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      FrameNode n;
      n.kind = NodeKind::SharedNumber;
      n.offset = handleIdx;
      frame_.nodes.push_back(n);
      return idx;
    }

    if (obj.isFunction(rt)) {
      throw facebook::jsi::JSError(rt, "[worklets] Functions cannot be cloned directly");
    }

    if (obj.isArrayBuffer(rt)) {
      auto ab = obj.getArrayBuffer(rt);
      size_t sz = ab.size(rt);
      uint32_t bufIdx = internArrayBuffer(rt, obj, ab);
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      FrameNode n;
      n.kind = NodeKind::ArrayBuffer;
      n.offset = bufIdx;
      n.length = static_cast<uint32_t>(sz);
      frame_.nodes.push_back(n);
      return idx;
    }

    TypedArrayKind viewKind = detectTypedArrayKind(rt, obj);
    if (viewKind != TypedArrayKind::None) {
      auto bufVal = obj.getProperty(rt, "buffer");
      auto bufObj = bufVal.asObject(rt);
      auto ab = bufObj.getArrayBuffer(rt);
      size_t byteOffset = static_cast<size_t>(obj.getProperty(rt, "byteOffset").asNumber());
      size_t byteLength = static_cast<size_t>(obj.getProperty(rt, "byteLength").asNumber());
      uint32_t bufIdx = internArrayBuffer(rt, bufObj, ab);
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      FrameNode n;
      n.kind = NodeKind::TypedArrayView;
      n.viewKind = viewKind;
      n.offset = bufIdx;
      n.length = static_cast<uint32_t>(byteLength);
      n.extra = static_cast<uint32_t>(byteOffset);
      frame_.nodes.push_back(n);
      return idx;
    }

    if (obj.isArray(rt)) {
      auto arr = obj.asArray(rt);
      size_t len = arr.size(rt);
      uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
      frame_.nodes.push_back(FrameNode{NodeKind::Array});
      std::vector<uint32_t> elemIndices;
      elemIndices.reserve(len);
      for (size_t i = 0; i < len; ++i) {
        elemIndices.push_back(encode(rt, arr.getValueAtIndex(rt, i), depth + 1));
      }
      uint32_t start = static_cast<uint32_t>(frame_.indices.size());
      frame_.indices.insert(frame_.indices.end(), elemIndices.begin(), elemIndices.end());
      frame_.nodes[idx].offset = start;
      frame_.nodes[idx].length = static_cast<uint32_t>(len);
      return idx;
    }

    auto propNames = obj.getPropertyNames(rt);
    size_t propCount = propNames.size(rt);
    uint32_t idx = static_cast<uint32_t>(frame_.nodes.size());
    frame_.nodes.push_back(FrameNode{NodeKind::Object});
    std::vector<uint32_t> pairs;
    pairs.reserve(propCount * 2);
    for (size_t i = 0; i < propCount; ++i) {
      auto keyStr = propNames.getValueAtIndex(rt, i).asString(rt);
      auto keyUtf8 = keyStr.utf8(rt);
      uint32_t keyIdx = internString(keyUtf8);
      auto propVal = obj.getProperty(rt, keyStr);
      uint32_t valIdx = encode(rt, propVal, depth + 1);
      pairs.push_back(keyIdx);
      pairs.push_back(valIdx);
    }
    uint32_t start = static_cast<uint32_t>(frame_.indices.size());
    frame_.indices.insert(frame_.indices.end(), pairs.begin(), pairs.end());
    frame_.nodes[idx].offset = start;
    frame_.nodes[idx].length = static_cast<uint32_t>(propCount);
    return idx;
  }

 private:
  uint32_t internArrayBuffer(
      facebook::jsi::Runtime &rt,
      const facebook::jsi::Object &bufObj,
      facebook::jsi::ArrayBuffer &ab) {
    BufferDedupTable &table = sharedBuffers_ ? *sharedBuffers_ : localBuffers_;
    for (const auto &entry : table) {
      if (facebook::jsi::Object::strictEquals(rt, entry.first, bufObj)) {
        uint32_t bufIdx = static_cast<uint32_t>(frame_.buffers.size());
        frame_.buffers.push_back(entry.second);
        return bufIdx;
      }
    }
    size_t sz = ab.size(rt);
    std::vector<uint8_t> raw(sz);
    if (sz > 0) {
      std::memcpy(raw.data(), ab.data(rt), sz);
    }
    auto shared = std::make_shared<OwnedMutableBuffer>(std::move(raw));
    table.emplace_back(facebook::jsi::Value(rt, bufObj).asObject(rt), shared);
    uint32_t bufIdx = static_cast<uint32_t>(frame_.buffers.size());
    frame_.buffers.push_back(std::move(shared));
    return bufIdx;
  }

  Frame &frame_;
  BufferDedupTable *sharedBuffers_ = nullptr;
  BufferDedupTable localBuffers_;
  std::unordered_map<std::string, uint32_t> stringTable_;
};

/// Lazy copy-on-read HostObject for large plain objects (> kLazyObjectKeyThreshold keys).
/// Preserves strict clone isolation via per-instance Frame-encoded `overrides_` (never mutates
/// shared Frame, and holds no jsi::Value handles or raw cache pointers, so runtime teardown is safe, P3).
/// Uses a lazy zero-copy string_view index into immutable `frame_->strings` for O(1) property lookup.
class LazyFrameObjectHostObject final : public facebook::jsi::HostObject {
 public:
  using DecodeNodeFn = std::function<facebook::jsi::Value(facebook::jsi::Runtime &, uint32_t)>;

  LazyFrameObjectHostObject(
      std::shared_ptr<const Frame> frame,
      uint32_t nodeIdx,
      bool usesKeyTable,
      DecodeNodeFn decodeNode)
      : frame_(std::move(frame)),
        nodeIdx_(nodeIdx),
        usesKeyTable_(usesKeyTable),
        decodeNode_(std::move(decodeNode)) {
    FC_ASSERT(frame_ != nullptr);
    FC_ASSERT(nodeIdx_ < frame_->nodes.size());
    FC_ASSERT(frame_->nodes[nodeIdx_].kind == NodeKind::Object);
  }

  const std::shared_ptr<const Frame> &frame() const noexcept { return frame_; }
  uint32_t nodeIdx() const noexcept { return nodeIdx_; }
  bool usesKeyTable() const noexcept { return usesKeyTable_; }
  bool hasOverrides() const noexcept { return !overrides_.empty(); }

  facebook::jsi::Value get(facebook::jsi::Runtime &rt, const facebook::jsi::PropNameID &name) override {
    auto key = name.utf8(rt);
    if (!overrides_.empty()) {
      auto ovIt = overrides_.find(key);
      if (ovIt != overrides_.end()) {
        return decodeOverride(rt, ovIt->second);
      }
    }
    ensureIndex();
    auto idxIt = index_.find(std::string_view(key));
    if (idxIt != index_.end()) {
      return decodeNode_(rt, idxIt->second);
    }
    return facebook::jsi::Value::undefined();
  }

  void set(facebook::jsi::Runtime &rt, const facebook::jsi::PropNameID &name, const facebook::jsi::Value &value) override;

  std::vector<facebook::jsi::PropNameID> getPropertyNames(facebook::jsi::Runtime &rt) override {
    FC_ASSERT(nodeIdx_ < frame_->nodes.size());
    const auto &node = frame_->nodes[nodeIdx_];
    FC_ASSERT(node.offset + node.length * 2 <= frame_->indices.size());
    std::vector<facebook::jsi::PropNameID> names;
    names.reserve(node.length + extraKeys_.size());
    const char *strBase = frame_->strings.data();
    for (uint32_t i = 0; i < node.length; ++i) {
      uint32_t keyRef = frame_->indices[node.offset + i * 2];
      uint32_t off = usesKeyTable_ ? frame_->keyTable[keyRef].first : frame_->nodes[keyRef].offset;
      uint32_t len = usesKeyTable_ ? frame_->keyTable[keyRef].second : frame_->nodes[keyRef].length;
      FC_ASSERT(off + len <= frame_->strings.size());
      names.push_back(facebook::jsi::PropNameID::forUtf8(
          rt, reinterpret_cast<const uint8_t *>(strBase + off), len));
    }
    for (const auto &ek : extraKeys_) {
      names.push_back(facebook::jsi::PropNameID::forUtf8(
          rt, reinterpret_cast<const uint8_t *>(ek.data()), ek.size()));
    }
    return names;
  }

 private:
  void ensureIndex() {
    if (indexBuilt_) return;
    indexBuilt_ = true;
    FC_ASSERT(nodeIdx_ < frame_->nodes.size());
    const auto &node = frame_->nodes[nodeIdx_];
    FC_ASSERT(node.offset + node.length * 2 <= frame_->indices.size());
    index_.reserve(node.length);
    const char *strBase = frame_->strings.data();
    for (uint32_t i = 0; i < node.length; ++i) {
      uint32_t keyRef = frame_->indices[node.offset + i * 2];
      uint32_t valNodeIdx = frame_->indices[node.offset + i * 2 + 1];
      uint32_t off = usesKeyTable_ ? frame_->keyTable[keyRef].first : frame_->nodes[keyRef].offset;
      uint32_t len = usesKeyTable_ ? frame_->keyTable[keyRef].second : frame_->nodes[keyRef].length;
      FC_ASSERT(off + len <= frame_->strings.size());
      FC_ASSERT(valNodeIdx < frame_->nodes.size());
      index_.emplace(std::string_view(strBase + off, len), valNodeIdx);
    }
  }

  facebook::jsi::Value decodeOverride(facebook::jsi::Runtime &rt, const std::shared_ptr<Frame> &f);

  std::shared_ptr<const Frame> frame_;
  uint32_t nodeIdx_;
  bool usesKeyTable_;
  DecodeNodeFn decodeNode_;
  bool indexBuilt_ = false;
  std::unordered_map<std::string_view, uint32_t> index_;
  std::unordered_map<std::string, std::shared_ptr<Frame>> overrides_;
  std::vector<std::string> extraKeys_;
};

class FrameDecoder {
 public:
  FrameDecoder(
      facebook::jsi::Runtime &rt,
      const Frame &frame,
      RuntimeMaterializationCache &cache,
      std::shared_ptr<const Frame> ownedFrame = nullptr,
      DecodedBufferTable *sharedDecodedBuffers = nullptr)
      : rt_(rt),
        frame_(frame),
        cache_(cache),
        ownedFrame_(std::move(ownedFrame)),
        sharedDecodedBuffers_(sharedDecodedBuffers) {}

  facebook::jsi::Value decode(uint32_t nodeIdx) {
    FC_ASSERT(nodeIdx < frame_.nodes.size());
    const FrameNode &n = frame_.nodes[nodeIdx];
    switch (n.kind) {
      case NodeKind::Undefined:
        return facebook::jsi::Value::undefined();
      case NodeKind::Null:
        return facebook::jsi::Value::null();
      case NodeKind::Bool:
        return facebook::jsi::Value(n.number != 0.0);
      case NodeKind::Number:
        return facebook::jsi::Value(n.number);
      case NodeKind::String:
        FC_ASSERT(n.offset + n.length <= frame_.strings.size());
        return facebook::jsi::String::createFromUtf8(
            rt_, reinterpret_cast<const uint8_t *>(frame_.strings.data() + n.offset), n.length);

      case NodeKind::Array: {
        FC_ASSERT(n.offset + n.length <= frame_.indices.size());
        auto arr = facebook::jsi::Array(rt_, n.length);
        for (uint32_t i = 0; i < n.length; ++i) {
          arr.setValueAtIndex(rt_, i, decode(frame_.indices[n.offset + i]));
        }
        return arr;
      }

      case NodeKind::Object: {
        FC_ASSERT(n.offset + n.length * 2 <= frame_.indices.size());
        if (ownedFrame_ && n.length > kLazyObjectKeyThreshold) {
          auto owned = ownedFrame_;
          auto ho = std::make_shared<LazyFrameObjectHostObject>(
              owned,
              nodeIdx,
              /*usesKeyTable=*/false,
              [owned](facebook::jsi::Runtime &r, uint32_t childIdx) {
                auto cacheShared = getSharedCacheForRuntime(r);
                FrameDecoder sub(r, *owned, *cacheShared, owned);
                return sub.decode(childIdx);
              });
          return facebook::jsi::Object::createFromHostObject(rt_, std::move(ho));
        }
        auto obj = facebook::jsi::Object(rt_);
        for (uint32_t i = 0; i < n.length; ++i) {
          uint32_t keyNodeIdx = frame_.indices[n.offset + i * 2];
          uint32_t valNodeIdx = frame_.indices[n.offset + i * 2 + 1];
          auto val = decode(valNodeIdx);
          auto propName = getOrCreatePropName(keyNodeIdx);
          obj.setProperty(rt_, propName, std::move(val));
        }
        return obj;
      }

      case NodeKind::ArrayBuffer: {
        FC_ASSERT(n.offset < frame_.buffers.size());
        return materializeArrayBuffer(frame_.buffers[n.offset]);
      }

      case NodeKind::TypedArrayView: {
        FC_ASSERT(n.offset < frame_.buffers.size());
        auto abVal = materializeArrayBuffer(frame_.buffers[n.offset]);
        const char *ctorName = typedArrayCtorName(n.viewKind);
        auto viewCtor = rt_.global().getPropertyAsFunction(rt_, ctorName);
        if (n.viewKind == TypedArrayKind::DataView) {
          return viewCtor.callAsConstructor(
              rt_, abVal, static_cast<double>(n.extra), static_cast<double>(n.length));
        }
        size_t elemSize = typedArrayElementSize(n.viewKind);
        return viewCtor.callAsConstructor(
            rt_, abVal, static_cast<double>(n.extra), static_cast<double>(n.length / elemSize));
      }

      case NodeKind::SharedNumber: {
        FC_ASSERT(n.offset < frame_.sharedNumbers.size());
        auto cell = frame_.sharedNumbers[n.offset];
        return facebook::jsi::Object::createFromHostObject(
            rt_, std::make_shared<SharedNumberHostObject>(std::move(cell)));
      }

      case NodeKind::Worklet: {
        FC_ASSERT(n.offset < frame_.worklets.size());
        const auto &rec = frame_.worklets[n.offset];
        return materializeWorklet(rec);
      }

      case NodeKind::External:
        return facebook::jsi::Value::undefined();
    }
    return facebook::jsi::Value::undefined();
  }

  facebook::jsi::Value materializeWorklet(const std::shared_ptr<WorkletRecord> &rec) {
    auto it = cache_.workletCache.find(rec->id);
    if (it != cache_.workletCache.end()) {
      auto locked = it->second.lock(rt_);
      if (!locked.isUndefined()) {
        return locked;
      }
    }

    auto codeFn = compileOrGetWorkletCode(rt_, cache_, rec->codeHash, rec->code);
    facebook::jsi::Value capturesVal = decodeFrameValue(rt_, rec->captures, cache_);

    auto binder = getOrCreateBinder();
    auto bound = binder.call(rt_, codeFn, capturesVal);
    if (bound.isObject()) {
      cache_.workletCache.insert_or_assign(rec->id, facebook::jsi::WeakObject(rt_, bound.asObject(rt_)));
      cache_.pruneIfNeeded(rt_);
    }
    return bound;
  }

  static facebook::jsi::Value decodeFrameValue(
      facebook::jsi::Runtime &rt,
      const std::shared_ptr<Frame> &f,
      RuntimeMaterializationCache &cache);

 private:
  std::shared_ptr<OwnedMutableBuffer> claimOrCloneBuffer(
      const std::shared_ptr<OwnedMutableBuffer> &buf) const {
    // Only hand off the backing buffer zero-copy when this Frame has no other owners
    // (one-shot transfer), so a shared/reused Frame's canonical bytes stay immutable.
    if (buf && ownedFrame_ && ownedFrame_.use_count() == 1 && buf->claim()) {
      return buf;
    }
    return std::make_shared<OwnedMutableBuffer>(buf ? buf->bytes() : std::vector<uint8_t>{});
  }

  facebook::jsi::PropNameID getOrCreatePropName(uint32_t keyNodeIdx) {
    FC_ASSERT(keyNodeIdx < frame_.nodes.size());
    const FrameNode &kn = frame_.nodes[keyNodeIdx];
    FC_ASSERT(kn.offset + kn.length <= frame_.strings.size());
    return cache_.internPropName(rt_, frame_.strings.data() + kn.offset, kn.length);
  }

  facebook::jsi::Function getOrCreateBinder() {
    constexpr uint64_t kBinderHash = 0xB14DE123456789ACULL;
    static const std::string kBinderCode =
        "(function(fn, c){ return function(a0, a1){ "
        "var n = arguments.length; "
        "if (n === 0) return fn(c); "
        "if (n === 1) return fn(c, a0); "
        "if (n === 2) return fn(c, a0, a1); "
        "var a = new Array(n + 1); a[0] = c; "
        "for (var i = 0; i < n; i++) a[i + 1] = arguments[i]; "
        "return fn.apply(undefined, a); }; })";
    return compileOrGetWorkletCode(rt_, cache_, kBinderHash, kBinderCode);
  }

  facebook::jsi::Value materializeArrayBuffer(const std::shared_ptr<OwnedMutableBuffer> &buf) {
    DecodedBufferTable &table = sharedDecodedBuffers_ ? *sharedDecodedBuffers_ : localDecodedBuffers_;
    if (buf) {
      auto it = table.find(buf.get());
      if (it != table.end()) {
        return facebook::jsi::Value(rt_, it->second);
      }
    }
    auto targetBuf = claimOrCloneBuffer(buf);
    auto ab = rt_.createArrayBuffer(std::move(targetBuf));
    if (buf) {
      table.emplace(buf.get(), facebook::jsi::Value(rt_, ab).asObject(rt_));
    }
    return ab;
  }

  facebook::jsi::Runtime &rt_;
  const Frame &frame_;
  RuntimeMaterializationCache &cache_;
  std::shared_ptr<const Frame> ownedFrame_;
  DecodedBufferTable *sharedDecodedBuffers_ = nullptr;
  DecodedBufferTable localDecodedBuffers_;
};

inline facebook::jsi::Value decodeInlineFrame(const Frame &f) {
  switch (f.inlineKind) {
    case NodeKind::Undefined: return facebook::jsi::Value::undefined();
    case NodeKind::Null: return facebook::jsi::Value::null();
    case NodeKind::Bool: return facebook::jsi::Value(f.inlineNumber != 0.0);
    case NodeKind::Number: return facebook::jsi::Value(f.inlineNumber);
    case NodeKind::String:
    case NodeKind::Object:
    case NodeKind::Array:
    case NodeKind::ArrayBuffer:
    case NodeKind::TypedArrayView:
    case NodeKind::Worklet:
    case NodeKind::SharedNumber:
    case NodeKind::External:
      return facebook::jsi::Value::undefined();
  }
  return facebook::jsi::Value::undefined();
}

inline facebook::jsi::Value FrameDecoder::decodeFrameValue(
    facebook::jsi::Runtime &rt,
    const std::shared_ptr<Frame> &f,
    RuntimeMaterializationCache &cache) {
  if (!f) return facebook::jsi::Value::undefined();
  if (f->isInline) {
    return decodeInlineFrame(*f);
  }
  if (f->nodes.empty()) return facebook::jsi::Value::undefined();
  FrameDecoder dec(rt, *f, cache, f);
  return dec.decode(0);
}

} // namespace detail

/// Encode a JS value into a single immutable Frame via one native JSI walk (P6).
inline std::shared_ptr<Frame> encodeFrame(
    facebook::jsi::Runtime &rt,
    const facebook::jsi::Value &val,
    detail::BufferDedupTable *sharedBuffers = nullptr) {
  if (val.isUndefined()) {
    auto frame = std::make_shared<Frame>();
    frame->isInline = true;
    frame->inlineKind = NodeKind::Undefined;
    return frame;
  }
  if (val.isNull()) {
    auto frame = std::make_shared<Frame>();
    frame->isInline = true;
    frame->inlineKind = NodeKind::Null;
    return frame;
  }
  if (val.isBool()) {
    auto frame = std::make_shared<Frame>();
    frame->isInline = true;
    frame->inlineKind = NodeKind::Bool;
    frame->inlineNumber = val.getBool() ? 1.0 : 0.0;
    return frame;
  }
  if (val.isNumber()) {
    auto frame = std::make_shared<Frame>();
    frame->isInline = true;
    frame->inlineKind = NodeKind::Number;
    frame->inlineNumber = val.asNumber();
    return frame;
  }
  // O(1) zero-copy return fast path for an unmodified lazy root Frame HostObject.
  if (val.isObject()) {
    auto obj = val.asObject(rt);
    if (obj.isHostObject<detail::LazyFrameObjectHostObject>(rt)) {
      auto ho = obj.getHostObject<detail::LazyFrameObjectHostObject>(rt);
      if (ho && ho->nodeIdx() == 0 && !ho->hasOverrides() && !ho->usesKeyTable()) {
        return std::const_pointer_cast<Frame>(ho->frame());
      }
    }
  }
  auto frame = std::make_shared<Frame>();
  detail::FrameEncoder enc(*frame, sharedBuffers);
  enc.encode(rt, val);
  return frame;
}

namespace detail {

inline void LazyFrameObjectHostObject::set(
    facebook::jsi::Runtime &rt,
    const facebook::jsi::PropNameID &name,
    const facebook::jsi::Value &value) {
  auto key = name.utf8(rt);
  ensureIndex();
  if (index_.find(std::string_view(key)) == index_.end() && overrides_.find(key) == overrides_.end()) {
    extraKeys_.push_back(key);
  }
  overrides_.insert_or_assign(std::move(key), encodeFrame(rt, value));
}

inline facebook::jsi::Value LazyFrameObjectHostObject::decodeOverride(
    facebook::jsi::Runtime &rt,
    const std::shared_ptr<Frame> &f) {
  if (!f) return facebook::jsi::Value::undefined();
  auto cache = getSharedCacheForRuntime(rt);
  return FrameDecoder::decodeFrameValue(rt, f, *cache);
}

} // namespace detail

/// Decode a Frame directly into target runtime rt (shared_ptr overload enables lazy HostObjects above kLazyObjectKeyThreshold keys).
inline facebook::jsi::Value decodeFrame(
    facebook::jsi::Runtime &rt,
    const std::shared_ptr<const Frame> &frame,
    RuntimeMaterializationCache &cache,
    detail::DecodedBufferTable *sharedDecodedBuffers = nullptr) {
  if (!frame) return facebook::jsi::Value::undefined();
  if (frame->isInline) {
    return detail::decodeInlineFrame(*frame);
  }
  if (frame->nodes.empty()) return facebook::jsi::Value::undefined();
  detail::FrameDecoder dec(rt, *frame, cache, frame, sharedDecodedBuffers);
  return dec.decode(0);
}

inline facebook::jsi::Value decodeFrame(
    facebook::jsi::Runtime &rt,
    const Frame &frame,
    RuntimeMaterializationCache &cache) {
  if (frame.isInline) {
    return detail::decodeInlineFrame(frame);
  }
  if (frame.nodes.empty()) return facebook::jsi::Value::undefined();
  detail::FrameDecoder dec(rt, frame, cache, nullptr);
  return dec.decode(0);
}

} // namespace worklets
