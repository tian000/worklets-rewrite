// Reference core for host-jsi: the simplest correct implementation of the
// bench::Core contract, written for this repo. Each worker runtime is a Hermes
// runtime on its own thread with a FIFO queue. Values cross runtimes as a
// C++ tree copied on every call (no caching), worklet code is compiled once
// per runtime and cached by source, shared numbers are host objects over a
// std::atomic<double>. It is a baseline and a check of the harness and the
// sanitizer presets, not a model of any shipped implementation.
//
// Contract v2: worklet values (makeWorklet) are a code string plus a captures
// tree serialized once at creation; each runtime keeps the function it built
// for a worklet value (held weakly, keyed by the value's identity), so a graph
// of worklets is materialized once per runtime, not on every send. The UI
// runtime is one more worker, and runNative posts to its thread, so native
// code and worklet calls never overlap. Code is prepared and compiled eagerly.
#include <bench/Core.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace jsi = facebook::jsi;

namespace bench {
namespace {

constexpr int kMaxDepth = 1000;

// --- shared numbers -----------------------------------------------------------

class SharedCell : public jsi::HostObject {
 public:
  explicit SharedCell(std::shared_ptr<std::atomic<double>> value) : value_(std::move(value)) {}

  jsi::Value get(jsi::Runtime &rt, const jsi::PropNameID &name) override {
    auto prop = name.utf8(rt);
    auto value = value_;
    if (prop == "get") {
      return jsi::Function::createFromHostFunction(rt, name, 0, [value](jsi::Runtime &, const jsi::Value &, const jsi::Value *, size_t) {
        return jsi::Value(value->load(std::memory_order_seq_cst));
      });
    }
    if (prop == "set") {
      return jsi::Function::createFromHostFunction(rt, name, 1, [value](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t n) {
        if (n < 1 || !args[0].isNumber()) throw jsi::JSError(r, "SharedNumber.set expects a number");
        value->store(args[0].asNumber(), std::memory_order_seq_cst);
        return jsi::Value::undefined();
      });
    }
    return jsi::Value::undefined();
  }

  std::shared_ptr<std::atomic<double>> value() const {
    return value_;
  }

 private:
  std::shared_ptr<std::atomic<double>> value_;
};

// --- value transfer -------------------------------------------------------------

struct Node;
using NodePtr = std::shared_ptr<Node>;

/// A worklet value on the main runtime: its code and its captures, serialized once at creation.
class WorkletHandle : public jsi::HostObject {
 public:
  WorkletHandle(std::string code, NodePtr captures) : code_(std::move(code)), captures_(std::move(captures)) {}
  jsi::Value get(jsi::Runtime &, const jsi::PropNameID &) override {
    return jsi::Value::undefined();
  }
  const std::string &code() const {
    return code_;
  }
  const NodePtr &captures() const {
    return captures_;
  }

 private:
  std::string code_;
  NodePtr captures_;
};

struct Node {
  enum class Kind { Undefined, Null, Bool, Number, String, Array, Object, Buffer, View, Cell, Error, Worklet };
  Kind kind = Kind::Undefined;
  bool boolean = false;
  double number = 0;
  std::string text; // string value, view constructor name, or error name
  std::string message;
  std::vector<NodePtr> items;
  std::vector<std::pair<std::string, NodePtr>> props;
  std::shared_ptr<std::vector<uint8_t>> bytes; // Buffer, and the backing buffer of a View
  size_t offset = 0;
  size_t length = 0;
  std::shared_ptr<std::atomic<double>> cell;
};

size_t estimateNodeBytes(const Node &node, int depth = 0) {
  if (depth > kMaxDepth) return 0;
  size_t total = sizeof(Node) + node.text.capacity() + node.message.capacity();
  if (node.bytes) total += node.bytes->capacity();
  total += node.items.capacity() * sizeof(NodePtr);
  for (const auto &item : node.items) {
    if (item) total += estimateNodeBytes(*item, depth + 1);
  }
  total += node.props.capacity() * sizeof(std::pair<std::string, NodePtr>);
  for (const auto &[k, v] : node.props) {
    total += k.capacity();
    if (v) total += estimateNodeBytes(*v, depth + 1);
  }
  return total;
}

class Serializer {
 public:
  explicit Serializer(jsi::Runtime &rt) : rt_(rt) {}

  NodePtr operator()(const jsi::Value &value, int depth = 0) {
    auto node = std::make_shared<Node>();
    if (depth > kMaxDepth) throw jsi::JSError(rt_, "value is nested too deeply to transfer");
    if (value.isUndefined()) return node;
    if (value.isNull()) {
      node->kind = Node::Kind::Null;
    } else if (value.isBool()) {
      node->kind = Node::Kind::Bool;
      node->boolean = value.getBool();
    } else if (value.isNumber()) {
      node->kind = Node::Kind::Number;
      node->number = value.getNumber();
    } else if (value.isString()) {
      node->kind = Node::Kind::String;
      node->text = value.getString(rt_).utf8(rt_);
    } else if (value.isObject()) {
      serializeObject(value.getObject(rt_), *node, depth);
    } else {
      throw jsi::JSError(rt_, "TypeError: this value type cannot be transferred between runtimes");
    }
    return node;
  }

 private:
  std::shared_ptr<std::vector<uint8_t>> bufferBytes(const jsi::ArrayBuffer &buffer) {
    uint8_t *data = buffer.data(rt_);
    auto it = buffers_.find(data);
    if (it != buffers_.end()) return it->second;
    auto bytes = std::make_shared<std::vector<uint8_t>>(data, data + buffer.size(rt_));
    buffers_.emplace(data, bytes);
    return bytes;
  }

  void serializeObject(const jsi::Object &obj, Node &node, int depth) {
    if (obj.isHostObject<SharedCell>(rt_)) {
      node.kind = Node::Kind::Cell;
      node.cell = obj.getHostObject<SharedCell>(rt_)->value();
      return;
    }
    if (obj.isHostObject<WorkletHandle>(rt_)) {
      auto handle = obj.getHostObject<WorkletHandle>(rt_);
      node.kind = Node::Kind::Worklet;
      node.text = handle->code();
      node.items.push_back(handle->captures());
      return;
    }
    if (obj.isFunction(rt_)) throw jsi::JSError(rt_, "TypeError: functions cannot be transferred between runtimes");
    if (obj.isArrayBuffer(rt_)) {
      node.kind = Node::Kind::Buffer;
      node.bytes = bufferBytes(obj.getArrayBuffer(rt_));
      return;
    }
    if (obj.isArray(rt_)) {
      auto array = obj.getArray(rt_);
      node.kind = Node::Kind::Array;
      size_t n = array.size(rt_);
      node.items.reserve(n);
      for (size_t i = 0; i < n; i++) node.items.push_back((*this)(array.getValueAtIndex(rt_, i), depth + 1));
      return;
    }
    if (isView(obj)) {
      node.kind = Node::Kind::View;
      node.text = obj.getPropertyAsObject(rt_, "constructor").getProperty(rt_, "name").getString(rt_).utf8(rt_);
      node.bytes = bufferBytes(obj.getPropertyAsObject(rt_, "buffer").getArrayBuffer(rt_));
      node.offset = static_cast<size_t>(obj.getProperty(rt_, "byteOffset").getNumber());
      node.length = static_cast<size_t>(obj.getProperty(rt_, node.text == "DataView" ? "byteLength" : "length").getNumber());
      return;
    }
    node.kind = Node::Kind::Object;
    auto names = obj.getPropertyNames(rt_);
    size_t n = names.size(rt_);
    node.props.reserve(n);
    for (size_t i = 0; i < n; i++) {
      auto key = names.getValueAtIndex(rt_, i).getString(rt_);
      node.props.emplace_back(key.utf8(rt_), (*this)(obj.getProperty(rt_, key), depth + 1));
    }
  }

  bool isView(const jsi::Object &obj) {
    if (!isViewFn_) {
      isViewFn_ = std::make_unique<jsi::Function>(rt_.global().getPropertyAsObject(rt_, "ArrayBuffer").getPropertyAsFunction(rt_, "isView"));
    }
    return isViewFn_->call(rt_, jsi::Value(rt_, obj)).getBool();
  }

  jsi::Runtime &rt_;
  std::unordered_map<const uint8_t *, std::shared_ptr<std::vector<uint8_t>>> buffers_;
  std::unique_ptr<jsi::Function> isViewFn_;
};

class VectorBuffer : public jsi::MutableBuffer {
 public:
  explicit VectorBuffer(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {}
  size_t size() const override {
    return bytes_.size();
  }
  uint8_t *data() override {
    return bytes_.data();
  }

 private:
  std::vector<uint8_t> bytes_;
};

using MaterializeFn = std::function<jsi::Value(const Node &worklet)>;

class Deserializer {
 public:
  explicit Deserializer(jsi::Runtime &rt, MaterializeFn materialize = nullptr) : rt_(rt), materialize_(std::move(materialize)) {}

  jsi::Value operator()(const Node &node) {
    switch (node.kind) {
      case Node::Kind::Undefined:
        return jsi::Value::undefined();
      case Node::Kind::Null:
        return jsi::Value::null();
      case Node::Kind::Bool:
        return jsi::Value(node.boolean);
      case Node::Kind::Number:
        return jsi::Value(node.number);
      case Node::Kind::String:
        return jsi::String::createFromUtf8(rt_, node.text);
      case Node::Kind::Array: {
        auto array = jsi::Array(rt_, node.items.size());
        for (size_t i = 0; i < node.items.size(); i++) array.setValueAtIndex(rt_, i, (*this)(*node.items[i]));
        return array;
      }
      case Node::Kind::Object: {
        auto obj = jsi::Object(rt_);
        for (const auto &[key, child] : node.props) obj.setProperty(rt_, jsi::PropNameID::forUtf8(rt_, key), (*this)(*child));
        return obj;
      }
      case Node::Kind::Buffer:
        return jsi::Value(rt_, buffer(node.bytes));
      case Node::Kind::View: {
        auto ctor = rt_.global().getPropertyAsFunction(rt_, node.text.c_str());
        auto buf = buffer(node.bytes);
        return ctor.callAsConstructor(rt_, jsi::Value(rt_, buf), jsi::Value(static_cast<double>(node.offset)), jsi::Value(static_cast<double>(node.length)));
      }
      case Node::Kind::Cell:
        return jsi::Object::createFromHostObject(rt_, std::make_shared<SharedCell>(node.cell));
      case Node::Kind::Error:
        return makeError(rt_, node.text, node.message);
      case Node::Kind::Worklet:
        if (!materialize_) throw jsi::JSError(rt_, "TypeError: a worklet cannot be materialized here");
        return materialize_(node);
    }
    return jsi::Value::undefined();
  }

  static jsi::Value makeError(jsi::Runtime &rt, const std::string &name, const std::string &message) {
    auto global = rt.global();
    auto ctorValue = global.getProperty(rt, name.c_str());
    auto ctor = ctorValue.isObject() && ctorValue.getObject(rt).isFunction(rt) ? ctorValue.getObject(rt).getFunction(rt) : global.getPropertyAsFunction(rt, "Error");
    auto error = ctor.callAsConstructor(rt, jsi::String::createFromUtf8(rt, message)).getObject(rt);
    error.setProperty(rt, "name", jsi::String::createFromUtf8(rt, name));
    return error;
  }

 private:
  jsi::Object buffer(const std::shared_ptr<std::vector<uint8_t>> &bytes) {
    auto it = buffers_.find(bytes.get());
    if (it != buffers_.end()) return it->second.getObject(rt_);
    jsi::ArrayBuffer created(rt_, std::make_shared<VectorBuffer>(*bytes));
    auto obj = jsi::Value(rt_, created);
    auto result = obj.getObject(rt_);
    buffers_.emplace(bytes.get(), std::move(obj));
    return result;
  }

  jsi::Runtime &rt_;
  MaterializeFn materialize_;
  std::unordered_map<const std::vector<uint8_t> *, jsi::Value> buffers_;
};

NodePtr errorNode(jsi::Runtime &rt, const jsi::JSError &e) {
  auto node = std::make_shared<Node>();
  node->kind = Node::Kind::Error;
  node->text = "Error";
  node->message = e.getMessage();
  try {
    auto &value = e.value();
    if (value.isObject()) {
      auto obj = value.getObject(rt);
      auto name = obj.getProperty(rt, "name");
      auto message = obj.getProperty(rt, "message");
      if (name.isString()) node->text = name.getString(rt).utf8(rt);
      if (message.isString()) node->message = message.getString(rt).utf8(rt);
    }
  } catch (...) {
  }
  return node;
}

// --- worker runtimes -----------------------------------------------------------

struct Call {
  std::string code;
  NodePtr captures;
  std::vector<NodePtr> args;
};

class Worker {
 public:
  Worker(std::string name, std::function<std::unique_ptr<jsi::Runtime>()> makeRuntime, std::atomic<int> &codeEntries)
      : name_(std::move(name)), codeEntries_(codeEntries) {
    std::promise<void> ready;
    auto started = ready.get_future();
    thread_ = std::thread([this, makeRuntime = std::move(makeRuntime), ready = std::move(ready)]() mutable {
      runtime_ = makeRuntime();
      ready.set_value();
      loop();
    });
    started.wait();
  }

  ~Worker() {
    stop();
  }

  void post(std::function<void(jsi::Runtime &)> task) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) throw std::runtime_error("runtime " + name_ + " has been destroyed");
      tasks_.push_back(std::move(task));
    }
    cv_.notify_one();
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) return;
      stopping_ = true;
    }
    cv_.notify_one();
    if (thread_.joinable()) thread_.join();
  }

  /// Run native code on this runtime's thread (contract v2 runNative).
  bool postNative(std::function<void(jsi::Runtime &)> fn) {
    try {
      post(std::move(fn));
      return true;
    } catch (const std::exception &) {
      return false;
    }
  }

  /// Run a worklet call on this runtime (worker thread only).
  NodePtr execute(const Call &call) {
    auto &rt = *runtime_;
    try {
      auto &fn = compile(call.code);
      Deserializer deserialize(rt, [this](const Node &worklet) { return materialize(worklet); });
      std::vector<jsi::Value> args;
      args.reserve(call.args.size() + 1);
      args.push_back(deserialize(*call.captures));
      for (const auto &a : call.args) args.push_back(deserialize(*a));
      auto result = fn.call(rt, static_cast<const jsi::Value *>(args.data()), args.size());
      return Serializer(rt)(result);
    } catch (const jsi::JSError &e) {
      return errorNode(rt, e);
    } catch (const jsi::JSIException &e) {
      auto node = std::make_shared<Node>();
      node->kind = Node::Kind::Error;
      node->text = "Error";
      node->message = e.what();
      return node;
    }
  }

 private:
  void loop() {
    for (;;) {
      std::function<void(jsi::Runtime &)> task;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return stopping_ || !tasks_.empty(); });
        if (tasks_.empty()) break; // stopping, queue drained
        task = std::move(tasks_.front());
        tasks_.pop_front();
      }
      task(*runtime_);
      runtime_->drainMicrotasks();
    }
    worklets_.clear();
    code_.clear(); // JS values must die before their runtime, on this thread
    runtime_.reset();
  }

  /// The function for a worklet value on this runtime: built once per value while it is alive.
  jsi::Value materialize(const Node &worklet) {
    auto &rt = *runtime_;
    const Node *key = worklet.items[0].get(); // the captures tree, owned by the worklet value
    auto it = worklets_.find(key);
    if (it != worklets_.end() && !it->second.first.expired()) {
      auto alive = it->second.second.lock(rt);
      if (alive.isObject()) return alive;
    }
    auto &fn = compile(worklet.text);
    Deserializer deserialize(rt, [this](const Node &w) { return materialize(w); });
    auto captures = deserialize(*worklet.items[0]);
    auto bound = fn.getPropertyAsFunction(rt, "bind").callWithThis(rt, fn, jsi::Value::undefined(), captures);
    if (worklets_.size() > 2 * sweepAt_) {
      for (auto i = worklets_.begin(); i != worklets_.end();) i = i->second.first.expired() ? worklets_.erase(i) : std::next(i);
      sweepAt_ = std::max<size_t>(64, worklets_.size());
    }
    worklets_.insert_or_assign(key, std::make_pair(std::weak_ptr<Node>(worklet.items[0]), jsi::WeakObject(rt, bound.getObject(rt))));
    return bound;
  }

  jsi::Function &compile(const std::string &code) {
    auto it = code_.find(code);
    if (it != code_.end()) return *it->second;
    auto &rt = *runtime_;
    // prepare + evaluatePrepared: on Hermes, evaluateJavaScript keeps ~127 KB per small module alive
    // (any compile mode); a prepared module compiled eagerly keeps ~4 KB (docs/GATES.md, many-worklets).
    auto prepared = rt.prepareJavaScript(std::make_shared<jsi::StringBuffer>(code), "worklet");
    auto value = rt.evaluatePreparedJavaScript(prepared);
    auto fn = std::make_unique<jsi::Function>(value.asObject(rt).asFunction(rt));
    auto &ref = *fn;
    code_.emplace(code, std::move(fn));
    codeEntries_++;
    return ref;
  }

  std::string name_;
  std::atomic<int> &codeEntries_;
  std::thread thread_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::function<void(jsi::Runtime &)>> tasks_;
  bool stopping_ = false;
  std::unique_ptr<jsi::Runtime> runtime_;
  std::unordered_map<std::string, std::unique_ptr<jsi::Function>> code_;
  std::unordered_map<const Node *, std::pair<std::weak_ptr<Node>, jsi::WeakObject>> worklets_;
  size_t sweepAt_ = 64;
};

// --- the core ---------------------------------------------------------------------

class ReferenceCore final : public Core {
 public:
  std::string name() const override {
    return "reference-jsi";
  }

  void install(jsi::Runtime &rt, const HostServices &host) override {
    host_ = host;
    auto core = jsi::Object(rt);
    auto def = [&](const char *name, unsigned argc, jsi::HostFunctionType fn) {
      core.setProperty(rt, name, jsi::Function::createFromHostFunction(rt, jsi::PropNameID::forAscii(rt, name), argc, std::move(fn)));
    };
    def("createRuntime", 1, [this](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t n) {
      return jsi::Value(createWorker(n > 0 && args[0].isString() ? args[0].getString(r).utf8(r) : "worker"));
    });
    def("destroyRuntime", 1, [this](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t) {
      std::unique_ptr<Worker> worker;
      {
        std::lock_guard<std::mutex> lock(runtimesMutex_);
        auto it = runtimes_.find(static_cast<int>(args[0].asNumber()));
        if (it == runtimes_.end() || it->first == uiRuntime_) return jsi::Value::undefined();
        worker = std::move(it->second);
        runtimes_.erase(it);
      }
      worker->stop();
      return jsi::Value::undefined();
    });
    def("uiRuntime", 0, [this](jsi::Runtime &, const jsi::Value &, const jsi::Value *, size_t) {
      if (!uiRuntime_) uiRuntime_ = createWorker("ui");
      return jsi::Value(uiRuntime_);
    });
    def("makeWorklet", 2, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t n) {
      if (n < 1 || !args[0].isString()) throw jsi::JSError(r, "makeWorklet(code, captures)");
      auto code = args[0].getString(r).utf8(r);
      auto captures = n > 1 ? Serializer(r)(args[1]) : std::make_shared<Node>();
      size_t nativeBytes = sizeof(WorkletHandle) + code.capacity() + (captures ? estimateNodeBytes(*captures) : 0);
      auto obj = jsi::Object::createFromHostObject(r, std::make_shared<WorkletHandle>(std::move(code), std::move(captures)));
      obj.setExternalMemoryPressure(r, nativeBytes);
      return obj;
    });
    def("runSync", 3, [this](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t n) {
      auto &worker = workerFor(r, args, n);
      auto call = makeCall(r, args, n);
      auto done = std::make_shared<std::promise<NodePtr>>();
      auto future = done->get_future();
      worker.post([&worker, call = std::move(call), done](jsi::Runtime &) { done->set_value(worker.execute(call)); });
      if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
        throw jsi::JSError(r, "runSync timed out after 30 s (deadlock or runaway worklet)");
      }
      syncCalls_++;
      return unwrap(r, *future.get());
    });
    def("runAsync", 3, [this](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t n) {
      auto &worker = workerFor(r, args, n);
      auto call = makeCall(r, args, n);
      int id = nextPromise_++;
      auto promiseCtor = r.global().getPropertyAsFunction(r, "Promise");
      auto executor = jsi::Function::createFromHostFunction(r, jsi::PropNameID::forAscii(r, "executor"), 2,
          [this, id](jsi::Runtime &rr, const jsi::Value &, const jsi::Value *a, size_t) {
            pending_.emplace(id, Pending{std::make_shared<jsi::Function>(a[0].asObject(rr).asFunction(rr)),
                                         std::make_shared<jsi::Function>(a[1].asObject(rr).asFunction(rr))});
            return jsi::Value::undefined();
          });
      auto promise = promiseCtor.callAsConstructor(r, executor);
      worker.post([this, &worker, id, call = std::move(call)](jsi::Runtime &) {
        auto result = worker.execute(call);
        host_.postToMain([this, id, result](jsi::Runtime &main) { settle(main, id, *result); });
      });
      asyncCalls_++;
      return promise;
    });
    def("makeSharedNumber", 1, [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t n) {
      auto value = std::make_shared<std::atomic<double>>(n > 0 && args[0].isNumber() ? args[0].asNumber() : 0);
      return jsi::Object::createFromHostObject(r, std::make_shared<SharedCell>(value));
    });
    def("stats", 0, [this](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) {
      auto obj = jsi::Object(r);
      for (const auto &[k, v] : stats()) obj.setProperty(r, k.c_str(), v);
      return obj;
    });
    rt.global().setProperty(rt, "__core", core);
  }

  std::map<std::string, double> stats() override {
    return {
        {"liveHandles", 0},
        {"codeEntries", static_cast<double>(codeEntries_.load())},
        {"runtimes", static_cast<double>(runtimeCount())},
        {"syncCalls", static_cast<double>(syncCalls_)},
        {"asyncCalls", static_cast<double>(asyncCalls_)},
        {"pendingPromises", static_cast<double>(pending_.size())},
    };
  }

  void shutdown() override {
    std::map<int, std::unique_ptr<Worker>> runtimes;
    {
      std::lock_guard<std::mutex> lock(runtimesMutex_);
      runtimes.swap(runtimes_);
    }
    for (auto &[id, worker] : runtimes) worker->stop();
    pending_.clear();
  }

  bool runNative(int id, std::function<void(jsi::Runtime &)> fn) override {
    std::lock_guard<std::mutex> lock(runtimesMutex_);
    auto it = runtimes_.find(id);
    return it != runtimes_.end() && it->second->postNative(std::move(fn));
  }

 private:
  struct Pending {
    std::shared_ptr<jsi::Function> resolve;
    std::shared_ptr<jsi::Function> reject;
  };

  int createWorker(const std::string &name) {
    auto make = [makeRuntimeWith = host_.makeRuntimeWith, name]() {
      return makeRuntimeWith(RuntimeOptions{name, CompileMode::Eager});
    };
    auto worker = std::make_unique<Worker>(name, make, codeEntries_);
    std::lock_guard<std::mutex> lock(runtimesMutex_);
    int id = nextRuntime_++;
    runtimes_.emplace(id, std::move(worker));
    return id;
  }

  Worker &workerFor(jsi::Runtime &r, const jsi::Value *args, size_t n) {
    if (n < 3 || !args[0].isNumber() || !args[1].isString()) throw jsi::JSError(r, "expected (runtimeId, code, captures, ...args)");
    std::lock_guard<std::mutex> lock(runtimesMutex_);
    auto it = runtimes_.find(static_cast<int>(args[0].asNumber()));
    if (it == runtimes_.end()) throw jsi::JSError(r, "unknown or destroyed runtime");
    return *it->second;
  }

  static Call makeCall(jsi::Runtime &r, const jsi::Value *args, size_t n) {
    Serializer serialize(r);
    Call call{args[1].getString(r).utf8(r), serialize(args[2]), {}};
    for (size_t i = 3; i < n; i++) call.args.push_back(serialize(args[i]));
    return call;
  }

  static jsi::Value unwrap(jsi::Runtime &r, const Node &result) {
    if (result.kind == Node::Kind::Error) throw jsi::JSError(r, Deserializer::makeError(r, result.text, result.message));
    return Deserializer(r)(result);
  }

  size_t runtimeCount() {
    std::lock_guard<std::mutex> lock(runtimesMutex_);
    return runtimes_.size();
  }

  void settle(jsi::Runtime &r, int id, const Node &result) {
    auto it = pending_.find(id);
    if (it == pending_.end()) return;
    auto pending = std::move(it->second);
    pending_.erase(it);
    if (result.kind == Node::Kind::Error) pending.reject->call(r, Deserializer::makeError(r, result.text, result.message));
    else pending.resolve->call(r, Deserializer(r)(result));
  }

  HostServices host_;
  std::mutex runtimesMutex_;
  std::map<int, std::unique_ptr<Worker>> runtimes_;
  int uiRuntime_ = 0;
  std::unordered_map<int, Pending> pending_;
  std::atomic<int> codeEntries_{0};
  int nextRuntime_ = 1;
  int nextPromise_ = 1;
  long syncCalls_ = 0;
  long asyncCalls_ = 0;
};

} // namespace

std::unique_ptr<Core> createCore() {
  return std::make_unique<ReferenceCore>();
}

} // namespace bench
