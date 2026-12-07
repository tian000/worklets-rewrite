#include <worklets/Core/EngineInternal.h>

namespace worklets {

jsi::Object makeSynchronizableJSObject(
    jsi::Runtime &rt,
    std::shared_ptr<SynchronizableCell> cell,
    std::weak_ptr<FrameCoreEngine> weakEngine) {
  auto obj = jsi::Object(rt);
  obj.setNativeState(rt, std::make_shared<SynchronizableBrand>(cell));
  obj.setProperty(rt, "__serializableRef", jsi::Value(true));
  obj.setProperty(rt, "__synchronizableRef", jsi::Value(true));

  obj.setProperty(
      rt,
      "getDirty",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, ""),
          0,
          [cell](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) {
            return cell->getDirty(r);
          }));

  obj.setProperty(
      rt,
      "getBlocking",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, ""),
          0,
          [cell](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) {
            return cell->getBlocking(r);
          }));

  obj.setProperty(
      rt,
      "setBlocking",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, ""),
          1,
          [cell, weakEngine](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) {
            auto eng = weakEngine.lock();
            if (!eng) throw jsi::JSError(r, "[worklets] Engine destroyed");
            cell->setBlocking(r, *eng, argAt(args, count, 0));
            return jsi::Value::undefined();
          }));

  obj.setProperty(
      rt,
      "lock",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, ""),
          0,
          [cell](jsi::Runtime &, const jsi::Value &, const jsi::Value *, size_t) {
            cell->lock();
            return jsi::Value::undefined();
          }));

  obj.setProperty(
      rt,
      "unlock",
      jsi::Function::createFromHostFunction(
          rt,
          jsi::PropNameID::forAscii(rt, ""),
          0,
          [cell](jsi::Runtime &, const jsi::Value &, const jsi::Value *, size_t) {
            cell->unlock();
            return jsi::Value::undefined();
          }));

  if (cell->isFixed()) {
    obj.setProperty(
        rt,
        "setDirty",
        jsi::Function::createFromHostFunction(
            rt,
            jsi::PropNameID::forAscii(rt, ""),
            1,
            [cell](jsi::Runtime &r, const jsi::Value &, const jsi::Value *args, size_t count) {
              cell->setDirty(r, argAt(args, count, 0));
              return jsi::Value::undefined();
            }));
  }

  return obj;
}


} // namespace worklets
