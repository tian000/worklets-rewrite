#include <worklets/Core/EngineInternal.h>

namespace worklets {

uint64_t FrameCoreEngine::registerRemoteFunction(jsi::Runtime &, jsi::Function fn) {
  static std::atomic<uint64_t> gNextRemoteFnId{1};
  uint64_t id = gNextRemoteFnId.fetch_add(1, std::memory_order_relaxed);
  MutexLock lock(remoteFnMu_);
  remoteFunctions_.emplace(id, std::make_shared<jsi::Function>(std::move(fn)));
  return id;
}

void FrameCoreEngine::scheduleReleaseRemoteFunction(uint64_t handleId) {
  if (remoteFnReleaseQueue_.push(handleId)) {
    auto weakSelf = weak_from_this();
    if (hooks_.scheduleOnRNThread) {
      hooks_.scheduleOnRNThread([weakSelf](jsi::Runtime &rnRt) {
        if (auto self = weakSelf.lock()) {
          self->drainRemoteFunctionReleases(rnRt);
        }
      });
    }
  }
}

void FrameCoreEngine::drainRemoteFunctionReleases(jsi::Runtime &) {
  while (true) {
    auto batch = remoteFnReleaseQueue_.drainStart();
    if (!batch.empty()) {
      MutexLock lock(remoteFnMu_);
      for (uint64_t id : batch) {
        remoteFunctions_.erase(id);
      }
    }
    if (!remoteFnReleaseQueue_.drainComplete()) {
      break;
    }
  }
}

void FrameCoreEngine::invokeRemoteFunctionOnRN(
    uint64_t handleId,
    std::shared_ptr<Serializable> argsSerializable,
    std::string callerStack) {
  auto weakSelf = weak_from_this();
  if (!hooks_.scheduleOnRNThread) return;
  hooks_.scheduleOnRNThread([weakSelf, handleId, argsSerializable = std::move(argsSerializable),
                             callerStack = std::move(callerStack)](jsi::Runtime &rnRt) {
    auto self = weakSelf.lock();
    if (!self || !self->rnAlive_.load(std::memory_order_acquire)) return;
    std::shared_ptr<jsi::Function> fn;
    {
      MutexLock lock(self->remoteFnMu_);
      auto it = self->remoteFunctions_.find(handleId);
      if (it != self->remoteFunctions_.end()) fn = it->second;
    }
    if (!fn) return;
    std::vector<jsi::Value> jsArgs;
    if (argsSerializable) {
      auto arrVal = argsSerializable->toJSValue(rnRt);
      if (arrVal.isObject() && arrVal.asObject(rnRt).isArray(rnRt)) {
        auto arr = arrVal.asObject(rnRt).asArray(rnRt);
        size_t n = arr.size(rnRt);
        jsArgs.reserve(n);
        for (size_t i = 0; i < n; ++i) {
          jsArgs.push_back(arr.getValueAtIndex(rnRt, i));
        }
      }
    }
    try {
      fn->call(rnRt, static_cast<const jsi::Value *>(jsArgs.data()), jsArgs.size());
    } catch (const jsi::JSError &e) {
      auto err = captureJSError(rnRt, e);
      err.stack = formatRemoteStack(rnRt, err.stack);
      if (!callerStack.empty()) {
        err.stack += "\n" + callerStack;
      }
      auto errObj = makeJSErrorObject(rnRt, err);
      auto custom = rnRt.global().getProperty(rnRt, "__reportFatalRemoteError");
      if (custom.isObject() && custom.asObject(rnRt).isFunction(rnRt)) {
        custom.asObject(rnRt).asFunction(rnRt).call(rnRt, errObj, jsi::Value(true));
      } else {
        auto eu = rnRt.global().getProperty(rnRt, "ErrorUtils");
        if (eu.isObject()) {
          auto report = eu.asObject(rnRt).getProperty(rnRt, "reportFatalError");
          if (report.isObject() && report.asObject(rnRt).isFunction(rnRt)) {
            report.asObject(rnRt).asFunction(rnRt).call(rnRt, errObj);
          }
        }
      }
    }
  });
}


std::shared_ptr<jsi::Function> FrameCoreEngine::lookupRemoteFunction(uint64_t handleId) {
  if (handleId == 0) return nullptr;
  MutexLock lock(remoteFnMu_);
  auto it = remoteFunctions_.find(handleId);
  return it == remoteFunctions_.end() ? nullptr : it->second;
}

size_t FrameCoreEngine::remoteFunctionCount() const {
  MutexLock lock(remoteFnMu_);
  return remoteFunctions_.size();
}

} // namespace worklets
