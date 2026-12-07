#include <worklets/Core/EngineInternal.h>

namespace worklets {

jsi::Object makeShareableJSObject(
    jsi::Runtime &rt,
    std::shared_ptr<ShareableCell> cell,
    std::weak_ptr<FrameCoreEngine> weakEngine) {
  int32_t currentRtId = 1;
  auto ridVal = rt.global().getProperty(rt, "__RUNTIME_ID");
  if (ridVal.isNumber()) {
    currentRtId = static_cast<int32_t>(ridVal.asNumber());
  } else {
    auto rkVal = rt.global().getProperty(rt, "__RUNTIME_KIND");
    if (rkVal.isNumber()) currentRtId = static_cast<int32_t>(rkVal.asNumber());
  }
  bool isHost = (currentRtId == cell->hostRuntimeId());

  if (isHost) {
    return cell->getOrCreateHostObject(rt);
  }

  auto obj = jsi::Object(rt);
  obj.setProperty(rt, "__shareableRef", jsi::Value(true));
  obj.setProperty(rt, "isHost", jsi::Value(false));
  obj.setNativeState(rt, std::make_shared<ShareableGuestBrand>(cell));

  obj.setProperty(
      rt,
      "getSync",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, "getSync"),
          0,
          [cell, weakEngine](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
            auto eng = weakEngine.lock();
            if (!eng) throw jsi::JSError(r, "[worklets] Engine destroyed");
            auto target = eng->findRuntimeById(cell->hostRuntimeId());
            if (!target || !target->managed()->isAlive()) {
              throw jsi::JSError(r, "[worklets] Shareable host runtime is not alive");
            }
            std::shared_ptr<Serializable> ser;
            CapturedJSError err;
            {
              auto &hostRt = target->guardedRuntime();
              ScopedGuardedRuntimeAccess guard(hostRt);
              try {
                cell->drainAsyncWrites(hostRt, target);
                auto hostObj = cell->getOrCreateHostObject(hostRt);
                auto val = hostObj.getProperty(hostRt, "value");
                ser = eng->encodeSerializable(hostRt, val);
              } catch (const jsi::JSError &e) {
                err = captureJSError(hostRt, e);
              }
            }
            if (err.hasError) throwCapturedJSError(r, err);
            return ser ? ser->toJSValue(r) : jsi::Value::undefined();
          }));

  obj.setProperty(
      rt,
      "getAsync",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, "getAsync"),
          0,
          [cell, weakEngine](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
            auto rk = r.global().getProperty(r, "__RUNTIME_KIND");
            if (!rk.isNumber() || static_cast<int32_t>(rk.asNumber()) != 1) {
              throw jsi::JSError(r, "[Worklets] `Shareable.getAsync` can only be called on the RN Runtime.");
            }
            auto eng = weakEngine.lock();
            if (!eng) throw jsi::JSError(r, "[worklets] Engine destroyed");
            auto target = eng->findRuntimeById(cell->hostRuntimeId());
            if (!target || !target->managed()->isAlive()) {
              throw jsi::JSError(r, "[worklets] Shareable host runtime is not alive");
            }
            std::shared_ptr<Serializable> ser;
            {
              auto &hostRt = target->guardedRuntime();
              cell->drainAsyncWrites(hostRt, target);
              auto hostObj = cell->getOrCreateHostObject(hostRt);
              ser = eng->encodeSerializable(hostRt, hostObj.getProperty(hostRt, "value"));
            }
            auto jsVal = ser ? ser->toJSValue(r) : jsi::Value::undefined();
            auto pCtor = r.global().getPropertyAsObject(r, "Promise");
            return pCtor.getPropertyAsFunction(r, "resolve").callWithThis(r, pCtor, jsVal);
          }));

  obj.setProperty(
      rt,
      "setSync",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, "setSync"),
          1,
          [cell, weakEngine](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
            auto eng = weakEngine.lock();
            if (!eng) throw jsi::JSError(r, "[worklets] Engine destroyed");
            auto target = eng->findRuntimeById(cell->hostRuntimeId());
            if (!target || !target->managed()->isAlive()) {
              throw jsi::JSError(r, "[worklets] Shareable host runtime is not alive");
            }
            auto argSer = eng->encodeSerializable(r, argAt(args, count, 0));
            CapturedJSError err;
            {
              auto &hostRt = target->guardedRuntime();
              ScopedGuardedRuntimeAccess guard(hostRt);
              try {
                auto hostObj = cell->getOrCreateHostObject(hostRt);
                auto decoded = argSer ? argSer->toJSValue(hostRt) : jsi::Value::undefined();
                if (decoded.isObject() && decoded.asObject(hostRt).isFunction(hostRt)) {
                  auto prev = hostObj.getProperty(hostRt, "value");
                  auto next = decoded.asObject(hostRt).asFunction(hostRt).call(hostRt, prev);
                  hostObj.setProperty(hostRt, "value", next);
                } else {
                  hostObj.setProperty(hostRt, "value", decoded);
                }
                if (target->runLoop()) target->runLoop()->drainMicrotasks(hostRt);
              } catch (const jsi::JSError &e) {
                err = captureJSError(hostRt, e);
              }
            }
            if (err.hasError) throwCapturedJSError(r, err);
            return jsi::Value::undefined();
          }));

  obj.setProperty(
      rt,
      "setAsync",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, "setAsync"),
          1,
          [cell, weakEngine](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) -> jsi::Value {
            auto eng = weakEngine.lock();
            if (!eng) return jsi::Value::undefined();
            auto target = eng->findRuntimeById(cell->hostRuntimeId());
            if (!target || !target->managed()->isAlive()) return jsi::Value::undefined();
            auto argSer = eng->encodeSerializable(r, argAt(args, count, 0));
            cell->enqueueAsyncWrite(std::move(argSer));
            auto applyOnHost = [cell, target](jsi::Runtime &hostRt) {
              try {
                cell->drainAsyncWrites(hostRt, target);
              } catch (...) {
              }
            };
            if (target->id() == 2 && eng->uiScheduler()) {
              eng->uiScheduler()->scheduleOnUI([target, applyOnHost = std::move(applyOnHost)]() mutable {
                if (target->managed()->isAlive()) {
                  auto &grt = target->guardedRuntime();
                  ScopedGuardedRuntimeAccess guard(grt);
                  applyOnHost(grt);
                }
              });
            } else {
              target->managed()->scheduleJob(
                  [applyOnHost = std::move(applyOnHost)](jsi::Runtime &hostRt, RuntimeMaterializationCache &) mutable {
                    applyOnHost(hostRt);
                  });
            }
            return jsi::Value::undefined();
          }));

  if (cell->guestDecorator()) {
    auto dec = cell->guestDecorator()->toJSValue(rt);
    if (dec.isObject() && dec.asObject(rt).isFunction(rt)) {
      auto res = dec.asObject(rt).asFunction(rt).call(rt, obj);
      if (res.isObject()) return res.asObject(rt);
    }
  }
  return obj;
}


} // namespace worklets
