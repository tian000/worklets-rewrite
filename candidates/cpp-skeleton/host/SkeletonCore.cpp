// bench::Core adapter for the desktop JSI host. The skeleton implements
// nothing yet, so every __core call throws "not implemented"; replace these
// with calls into the candidate's runtime and serialization code as they land.
#include <bench/Core.h>
#include <worklets/Compat/StableApi.h>

namespace jsi = facebook::jsi;

namespace bench {
namespace {

class SkeletonCore final : public Core {
 public:
  std::string name() const override {
    return "cpp-skeleton";
  }

  void install(jsi::Runtime &rt, const HostServices &) override {
    auto core = jsi::Object(rt);
    for (const char *name : {"createRuntime", "destroyRuntime", "runSync", "runAsync", "makeSharedNumber"}) {
      std::string fnName = name;
      core.setProperty(rt, name, jsi::Function::createFromHostFunction(rt, jsi::PropNameID::forAscii(rt, name), 0,
          [fnName](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) -> jsi::Value {
            throw jsi::JSError(r, "[worklets cpp-skeleton] __core." + fnName + " is not implemented yet");
          }));
    }
    core.setProperty(rt, "stats", jsi::Function::createFromHostFunction(rt, jsi::PropNameID::forAscii(rt, "stats"), 0,
        [](jsi::Runtime &r, const jsi::Value &, const jsi::Value *, size_t) {
          auto obj = jsi::Object(r);
          obj.setProperty(r, "liveHandles", 0);
          return obj;
        }));
    // Exercise the stable API's one implemented helper so the link is real.
    (void)worklets::Serializable::undefined();
    rt.global().setProperty(rt, "__core", core);
  }

  std::map<std::string, double> stats() override {
    return {{"liveHandles", 0}};
  }

  void shutdown() override {}
};

} // namespace

std::unique_ptr<Core> createCore() {
  return std::make_unique<SkeletonCore>();
}

} // namespace bench
