#include <hermes/hermes.h>
#include <jsi/jsi.h>
#include <worklets/Core/Frame.h>
#include <worklets/Core/GuardedRuntime.h>
#include <worklets/Core/ThreadSafety.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace worklets;
namespace jsi = facebook::jsi;

static int gFailures = 0;

#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));   \
      ++gFailures;                                                             \
    }                                                                          \
  } while (0)

static std::unique_ptr<jsi::Runtime> makeEagerHermes() {
  auto cfg = hermes::vm::RuntimeConfig::Builder().withCompilationMode(hermes::vm::ForceEagerCompilation).build();
  return facebook::hermes::makeHermesRuntime(cfg);
}

static void testOwnedMutableBufferSingleClaimAndIsolation() {
  auto rt1 = makeEagerHermes();
  auto rt2 = makeEagerHermes();
  RuntimeOwnershipCoordinator coord;
  GuardedRuntime grt1(std::move(rt1), coord, coord.registerRuntime());
  GuardedRuntime grt2(std::move(rt2), coord, coord.registerRuntime());

  // 1. Direct OwnedMutableBuffer claim semantics
  auto raw = std::make_shared<OwnedMutableBuffer>(std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8});
  EXPECT(raw->claim() == true, "first claim must succeed (zero-copy)");
  EXPECT(raw->claim() == false, "second claim must return false (trigger clone)");

  // 2. Encode ArrayBuffer + DataView(offset=4, len=4) + two aliased views from grt1
  std::shared_ptr<Frame> frame;
  {
    ScopedGuardedRuntimeAccess g(grt1);
    auto v = grt1.evaluateJavaScript(
        std::make_shared<jsi::StringBuffer>(
            "(function(){ var b = new ArrayBuffer(12); var u = new Uint8Array(b); "
            "for (var i = 0; i < 12; i++) u[i] = i + 10; "
            "return { ab: b, u1: new Uint8Array(b, 0, 8), u2: new Uint8Array(b, 4, 4), dv: new DataView(b, 4, 4) }; })()"),
        "test.js");
    frame = encodeFrame(grt1, v);
  }

  // 3. First decode into grt2: zero-copy claim, diamond identity & aliasing, DataView byteOffset=4
  {
    ScopedGuardedRuntimeAccess g(grt2);
    auto cache = grt2.materializationCache();
    auto d1 = decodeFrame(grt2, std::static_pointer_cast<const Frame>(frame), *cache);
    auto checkFn = grt2.evaluateJavaScript(
        std::make_shared<jsi::StringBuffer>(
            "(function(o){ "
            "var same = (o.u1.buffer === o.u2.buffer) && (o.u1.buffer === o.ab); "
            "var dvOk = (o.dv instanceof DataView) && o.dv.byteOffset === 4 && o.dv.byteLength === 4 && o.dv.getUint8(0) === 14; "
            "o.u1[4] = 0xAA; "
            "var aliasOk = (o.u2[0] === 0xAA); "
            "return same && dvOk && aliasOk; })"),
        "check1.js")
                       .asObject(grt2)
                       .asFunction(grt2);
    auto ok1 = checkFn.call(grt2, d1);
    EXPECT(ok1.isBool() && ok1.getBool(), "first decode preserves diamond ArrayBuffer identity, aliasing & DataView offset");

    // 4. Second decode of the SAME Frame must clone (not see 0xAA from the first decode)
    auto d2 = decodeFrame(grt2, std::static_pointer_cast<const Frame>(frame), *cache);
    auto checkIso = grt2.evaluateJavaScript(
        std::make_shared<jsi::StringBuffer>("(function(o){ return o.u2[0] === 14 && o.dv.getUint8(0) === 14; })"),
        "check2.js")
                        .asObject(grt2)
                        .asFunction(grt2);
    auto ok2 = checkIso.call(grt2, d2);
    EXPECT(ok2.isBool() && ok2.getBool(), "second decode of same Frame must clone buffer for strict isolation");
  }

  grt1.destroyUnderlying();
  grt2.destroyUnderlying();
}

static void testLazyHostObjectIsolationAndPropNameEviction() {
  auto rt1 = makeEagerHermes();
  auto rt2 = makeEagerHermes();
  RuntimeOwnershipCoordinator coord;
  GuardedRuntime grt1(std::move(rt1), coord, coord.registerRuntime());
  GuardedRuntime grt2(std::move(rt2), coord, coord.registerRuntime());

  // 1. 64-key plain object (> kLazyObjectKeyThreshold=32) -> LazyFrameObjectHostObject
  std::shared_ptr<Frame> wideFrame;
  {
    ScopedGuardedRuntimeAccess g(grt1);
    auto v = grt1.evaluateJavaScript(
        std::make_shared<jsi::StringBuffer>(
            "(function(){ var o = {}; for (var i = 0; i < 64; i++) o['k' + i] = i * 10; return o; })()"),
        "wide.js");
    wideFrame = encodeFrame(grt1, v);
  }

  {
    ScopedGuardedRuntimeAccess g(grt2);
    auto cache = grt2.materializationCache();
    auto dec1 = decodeFrame(grt2, std::static_pointer_cast<const Frame>(wideFrame), *cache);
    EXPECT(
        dec1.isObject() && dec1.asObject(grt2).isHostObject<detail::LazyFrameObjectHostObject>(grt2),
        "64-key plain object should hydrate as LazyFrameObjectHostObject");

    // Mutate dec1 via set() and verify getPropertyNames() + clone isolation on a second decode
    auto testFn = grt2.evaluateJavaScript(
        std::make_shared<jsi::StringBuffer>(
            "(function(a, b){ "
            "var kCount = Object.keys(a).length; "
            "a.k5 = 9999; a.extraKey = 42; "
            "var kCountAfter = Object.keys(a).length; "
            "return kCount === 64 && kCountAfter === 65 && a.k5 === 9999 && a.extraKey === 42 && b.k5 === 50 && b.extraKey === undefined; })"),
        "lazycheck.js")
                      .asObject(grt2)
                      .asFunction(grt2);
    auto dec2 = decodeFrame(grt2, std::static_pointer_cast<const Frame>(wideFrame), *cache);
    auto ok = testFn.call(grt2, dec1, dec2);
    EXPECT(ok.isBool() && ok.getBool(), "LazyFrameObjectHostObject preserves getPropertyNames and set() clone isolation");
  }

  // 2. > 4,096 unique keys nested across objects (forces propNameCache eviction mid-hydration)
  std::shared_ptr<Frame> bigKeyFrame;
  {
    ScopedGuardedRuntimeAccess g(grt1);
    auto v = grt1.evaluateJavaScript(
        std::make_shared<jsi::StringBuffer>(
            "(function(){ "
            "var root = {}; var cur = root; "
            "for (var lvl = 0; lvl < 25; lvl++) { "
            "  var next = {}; "
            "  for (var k = 0; k < 200; k++) cur['u_' + lvl + '_' + k] = lvl * 1000 + k; "
            "  cur['next_' + lvl] = next; cur = next; "
            "} return root; })()"),
        "evict.js");
    bigKeyFrame = encodeFrame(grt1, v);
  }
  {
    ScopedGuardedRuntimeAccess g(grt2);
    auto cache = grt2.materializationCache();
    auto dec = decodeFrame(grt2, std::static_pointer_cast<const Frame>(bigKeyFrame), *cache);
    auto verifyFn = grt2.evaluateJavaScript(
        std::make_shared<jsi::StringBuffer>(
            "(function(r){ var c = r; for (var l = 0; l < 25; l++) { "
            "if (c['u_' + l + '_199'] !== l * 1000 + 199) return false; c = c['next_' + l]; } return true; })"),
        "verify_evict.js")
                        .asObject(grt2)
                        .asFunction(grt2);
    auto ok = verifyFn.call(grt2, dec);
    EXPECT(ok.isBool() && ok.getBool(), ">4096-key PropNameID cache eviction must remain 100% valid");
    EXPECT(cache->propNameCache.size() <= kPropNameCacheMaxEntries, "propNameCache stays within cap");
  }

  grt1.destroyUnderlying();
  grt2.destroyUnderlying();
}

static void testGuardedRuntimeDeadlockAndTeardownWhileWaiting() {
  // 1. Cyclic A <-> B deadlock detection
  {
    RuntimeOwnershipCoordinator coord;
    OwnershipRuntimeId idA = coord.registerRuntime();
    OwnershipRuntimeId idB = coord.registerRuntime();
    std::atomic<int> ready{0};
    std::atomic<int> deadlocks{0};

    std::thread t1([&]() {
      EXPECT(coord.acquire(idA) == AcquireStatus::Acquired, "t1 acquires A");
      ready.fetch_add(1, std::memory_order_acq_rel);
      while (ready.load(std::memory_order_acquire) < 2) std::this_thread::yield();
      auto st = coord.acquire(idB);
      if (st == AcquireStatus::DeadlockDetected) {
        deadlocks.fetch_add(1, std::memory_order_relaxed);
      } else if (st == AcquireStatus::Acquired) {
        coord.release(idB);
      }
      coord.release(idA);
    });

    std::thread t2([&]() {
      EXPECT(coord.acquire(idB) == AcquireStatus::Acquired, "t2 acquires B");
      ready.fetch_add(1, std::memory_order_acq_rel);
      while (ready.load(std::memory_order_acquire) < 2) std::this_thread::yield();
      auto st = coord.acquire(idA);
      if (st == AcquireStatus::DeadlockDetected) {
        deadlocks.fetch_add(1, std::memory_order_relaxed);
      } else if (st == AcquireStatus::Acquired) {
        coord.release(idA);
      }
      coord.release(idB);
    });

    t1.join();
    t2.join();
    EXPECT(deadlocks.load() >= 1, "cyclic A<->B acquire must detect deadlock and return without hanging");
  }

  // 2. Teardown while another thread is waiting to acquire
  {
    RuntimeOwnershipCoordinator coord;
    OwnershipRuntimeId id = coord.registerRuntime();
    EXPECT(coord.acquire(id) == AcquireStatus::Acquired, "main acquires runtime");

    std::atomic<bool> waiterStarted{false};
    std::atomic<AcquireStatus> waiterStatus{AcquireStatus::Acquired};
    std::thread waiter([&]() {
      waiterStarted.store(true, std::memory_order_release);
      waiterStatus.store(coord.acquire(id), std::memory_order_release);
    });

    while (!waiterStarted.load(std::memory_order_acquire)) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    coord.release(id);
    coord.destroyRuntime(id);
    waiter.join();

    auto st = waiterStatus.load(std::memory_order_acquire);
    EXPECT(
        st == AcquireStatus::Destroyed || st == AcquireStatus::Acquired,
        "waiter must unblock cleanly when runtime is released/destroyed");
    if (st == AcquireStatus::Acquired) {
      coord.release(id);
    }
    EXPECT(coord.acquire(id) == AcquireStatus::Destroyed, "post-destroy acquire must return Destroyed");
  }
}

int main() {
  testOwnedMutableBufferSingleClaimAndIsolation();
  testLazyHostObjectIsolationAndPropNameEviction();
  testGuardedRuntimeDeadlockAndTeardownWhileWaiting();
  if (gFailures == 0) {
    std::printf("CoreRuntimeTests: ALL PASSED\n");
    return 0;
  }
  std::fprintf(stderr, "CoreRuntimeTests: %d FAILURE(S)\n", gFailures);
  return 1;
}
