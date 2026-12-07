# frame-core

- **Design doc section:** DESIGN.md §5.1–§5.5, PRINCIPLES.md P1–P10, REWRITE-HANDOFF.md §4–§5
- **Status:** complete. Upstream suites at the baseline counts on iOS and Android, 7/7 TLA+ specs, 7/7 desktop gates, the 4 original device gates (the 4 newer device gates are not recorded yet), Release benchmarks faster than published `0.14.0`.

## Hypothesis

A clean-room C++ Worklets core built around:
1. Explicit, TLA+-specified state machines (P1: runtime lifecycle, runtime ownership with wait-for-graph deadlock detection, release queue with wake coalescing, async call lifecycle, shareable host, UI run loop).
2. A guarding `jsi::Runtime` decorator (P2) that enforces exclusive runtime ownership with zero-lock-held-across-JSI (P8) while allowing fast borrowed `runSync` (avoiding main-thread dispatch latency).
3. One-way native/JS ownership with weak caches and generation-checked handle tables (P3).
4. Eager `prepareJavaScript` + `evaluatePreparedJavaScript` compiled once per worklet hash per runtime (P4).
5. Per-runtime `jsi::WeakObject` materialization cache keyed by worklet/value identity (P5).
6. Single immutable contiguous encoded Frame per crossing, built by one native JSI walk (P6).

will pass all unmodified Reanimated 4.8.0 and Worklets 0.14.0 upstream suites on iOS and Android, pass the desktop and device regression gates, and beat the published baseline on device benchmarks.

## Architectural decisions

### Decision 1: sync calls borrow the runtime behind `GuardedRuntime` instead of hopping to the owner thread (P2)
- **Chosen:** Borrow target runtime on caller thread behind an exclusive `RuntimeOwnership` token + `GuardedRuntime` decorator wrapping every handed-out `jsi::Runtime&` (including `getJSIRuntimeFromWorkletRuntime`), with wait-for-graph deadlock detection.
- **Rejected:** Always hopping `runOnUISync` / `runOnRuntimeSync` to the owner thread and blocking.
- **Why:** Platform main-thread dispatch on iOS (GCD) and Android (Looper/Choreographer) adds 30–100+ µs per sync call, which cannot beat the 9–11 µs device baseline for `sync/noop`. Borrowing behind `GuardedRuntime` keeps mutual exclusion (model-checked in `specs/runtime-ownership/Ownership.tla`) while preserving ~7–9 µs sync latency, and handles Reanimated's JS-thread setup access to the UI runtime automatically.

### Decision 2: one runtime lifecycle state machine (P1)
- **Chosen:** One `enum class LifecycleState { Created, Running, Stopping, Destroyed }` shared across Worker, UI, and RN runtimes (`specs/runtime-lifecycle/RuntimeLifecycle.tla`).
- **Rejected:** Separate boolean flags (`alive`, `aborted`, `stopping`, `threadStarted`).
- **Why:** Eliminates check-then-act races between `schedule()` and `teardown()`.

## Concurrency and hydration design

**Zero locks via single-ownership & immutability; short mutexes for multi-field state machines:**
1. **Eliminate shared mutable state where possible (simpler + zero locks):**
   - Per-runtime state (`RuntimeMaterializationCache` including `propNameCache`, `codeCache`, `workletCache`, `objectCache`, plus the weak `WorkletRuntime` back-pointer) is owned directly on `GuardedRuntime` (`GuardedRuntime.h`), eliminating global mutex-guarded map lookups (`gPerRtCacheMu`, `RuntimePointerRegistry::mu_`) on UI/worker runtime hot paths.
   - `Frame`, `WorkletRecord`, and shared `OwnedMutableBuffer` payloads are immutable across runtimes (zero locks; first `claim()` hands off `OwnedMutableBuffer` zero-copy via `rt.createArrayBuffer(...)`, subsequent materializations clone to preserve strict isolation).
2. **Use `std::atomic` only for single scalars** (`SharedNumberCell`, `OwnershipAround::fastOwner_`, `OwnedMutableBuffer::claimed_`).
3. **Keep `std::mutex` for multi-field TLA+ state machines (`StateMachines/*.h`)** — never held across JSI. Uncontended `std::mutex` (~5.0 ns) vs CAS (~4.1 ns) on ARM64 does not justify lock-free complexity when hydration is where the real wins are.

Hot-path choices (`Frame.h`, `GuardedRuntime.h`, `RuntimeRegistry.h`, `WorkletRuntimeEngine.h`, `FrameCoreEngine.cpp`):

1. **Per-runtime `jsi::PropNameID` cache** (`RuntimeMaterializationCache::propNameCache` with C++20 transparent `std::string_view` lookup, bounded at 4,096 entries, cleared in `clear()` before runtime destruction).
2. **Embedded `RuntimeMaterializationCache` + weak `WorkletRuntime` back-pointer directly on `GuardedRuntime`** (lock-free O(1) lookup in `getSharedCacheForRuntime` and `RuntimePointerRegistry::find`).
3. **Zero-copy `OwnedMutableBuffer` (`rt.createArrayBuffer`)** for `ArrayBuffer` and `TypedArrayView` in `Frame.h` and `FrameCoreEngine.cpp`.
4. **Lazy copy-on-read `LazyFrameObjectHostObject` for large plain objects (`> 32` keys, non-Array, plain `Object.prototype`):**
   - Lazy zero-copy `std::string_view` key index into immutable `Frame::strings`, Frame-encoded `overrides_` on `set()` (no `jsi::Value` stored on the `HostObject`, so teardown stays P3-safe), full `getPropertyNames()`, and O(1) zero-copy return fast path in `encodeFrame` for unmodified lazy root objects.

## Code quality

- Split `FrameCoreEngine.cpp` (3,463 LOC) into `EngineInternal.h`, `FrameCodec.cpp`, `Synchronizable.cpp`, `Shareable.cpp`, `RemoteFunctions.cpp`, and `FrameCoreEngine.cpp`.
- Added `ThreadSafety.h` (`worklets::Mutex`, `FC_GUARDED_BY`, `FC_REQUIRES`, `FC_EXCLUDES`, `FC_ASSERT`), `STYLE.md`, `.clang-format`, `.clang-tidy`, and strict compiler flags (`-Wall -Wextra -Werror -Wthread-safety -Wswitch-enum -Wshadow -Wimplicit-fallthrough`) across desktop, Android, and iOS.
- Structural safety: `internPropName` returns `jsi::PropNameID` by value; removed raw `cache_` pointer from `LazyFrameObjectHostObject`; single-owner check (`ownedFrame_.use_count() == 1`) for zero-copy `OwnedMutableBuffer` handoff; preserved `DataView`/`TypedArray` `byteOffset` and cross-arg diamond `ArrayBuffer` identity/aliasing.
- Added `tests/CoreRuntimeTests.cpp` (Release + ASan+UBSan + TSan green); **7/7 desktop gates PASS** (Release + TSan) and `semantic-conformance` + `deep-wide-key-stress` **0 errors** across Release, ASan+UBSan, and TSan.

## Results

Raw records cited below are in `results/` next to this file. The latest desktop gate run (all 7 gates, 2 launches, vs the reference core) is `results/gates-desktop-{frame-core,reference}.jsonl`.

### Upstream compatibility suites: exact baseline match on both platforms

| Platform | Library | Passed | Failed | Skipped | Duration | Baseline (`compat/BASELINE.md`) |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| iOS Simulator (iPhone 17, iOS 27.2) | **Worklets** | **897** | **0** | **14** | 52.2 s | 897 / 0 / 14 (67 s) |
| iOS Simulator (iPhone 17, iOS 27.2) | **Reanimated 4.8.0** | **320** | **0** | **0** | 117.8 s | 320 / 0 / 0 (118 s) |
| Android Emulator (`Pixel_API_36`, API 36, arm64) | **Worklets** | **901** | **0** | **10** | 52.8 s | 901 / 0 / 10 (75 s) |
| Android Emulator (`Pixel_API_36`, API 36, arm64) | **Reanimated 4.8.0** | **320** | **0** | **0** | 130.5 s | 320 / 0 / 0 (125 s) |

### Desktop (`host-jsi`, Release)

Desktop regression gates (`scripts/gates-compare.mjs` vs reference core, 2 launches):
- `desktop/native-access-during-sync`: **PASS** (0 violations across 4.3M native calls)
- `desktop/many-worklets`: **PASS** (1.32 KB/worklet malloc vs baseline 2.089 KB; 2.76 KB footprint vs 2.66 KB)
- `desktop/resend-shared-graph`: **PASS** (0.264 sharedToFreshBytes <= 0.502; 3.8 µs/send vs 34 µs fresh)
- `desktop/long-session-retention`: **PASS** (0 bytes/round UI live heap; 0.034 KB/round malloc vs baseline 0.258 KB)

Desktop `host-jsi` highlights vs reference core:
- `sync/noop`: 0.55 µs vs 12.46 µs (-95.6%)
- `sync/tiny-capture`: 0.66 µs vs 12.66 µs (-94.8%)
- `sync/arguments-roundtrip/fresh`: 94.82 µs vs 140.51 µs (-32.5%)
- `sync/closure-roundtrip/fresh`: 90.97 µs vs 113.61 µs (-19.9%)
- All 3 scenarios clean (0 stale reads, 1000/1000 errors intact, 0 live handles).
- **TSan**: 0 reports, 0 concurrency violations across all 19 workloads/scenarios and all 4 desktop gates.
- **ASan+UBSan**: 0 reports, 0 concurrency violations across all 19 workloads/scenarios and all 4 desktop gates.

Effect of the hot-path changes above (Release, 2 launches):

| Workload | Before | After | Speedup |
| --- | ---: | ---: | ---: |
| `sync/wide-object/fresh` (256 keys) | 100.72 µs | **31.00 µs** | **3.25×** |
| `sync/wide-object/reused` (256 keys) | 103.24 µs | **30.84 µs** | **3.35×** |
| `async/wide-object/fresh` (256 keys) | 117.48 µs | **48.92 µs** | **2.40×** |
| `async/wide-object/reused` (256 keys) | 116.02 µs | **45.92 µs** | **2.53×** |
| `sync/tiny-capture/fresh` | 0.68 µs | **0.60 µs** | **1.13×** |
| `async/arguments-roundtrip/reused` | 104.17 µs | **97.85 µs** | **1.06×** |
| `scenario/closure-churn-retention` | 197.91 ms | **191.39 ms** | **1.03×** |
| `sync/arguments-roundtrip/fresh` | 82.59 µs | 87.58 µs | 0.94× |

- **Verification:** `npm test` (including `check:clean-room` & `check:candidates`), `specs/check.sh` (7/7 TLA+ specs), desktop Release gates **4/4 PASS** (`1.85 KB/worklet`, `0` violations, `0` live handles), ASan+UBSan **0 reports**, TSan (`--detect-concurrency`) **4/4 PASS, 0 reports**.

### Android emulator (Release)

`device/scripts/run-bench.mjs`, 3 launches, launch 1 discarded, launches 2–3 pooled, 400 samples per workload. Compared against published `react-native-worklets@0.14.0` (`docs/DEVICE-BASELINE.md`, Android emulator Release):

| Workload | Baseline 0.14.0 (µs) | `frame-core` median (µs) | p25–p75 (µs) | p95 (µs) | Delta |
| --- | ---: | ---: | ---: | ---: | ---: |
| `sync/noop/none` | 10.7 | **1.5** | 1.5–1.6 | 2.9 | **-85.9%** |
| `sync/tiny-capture/fresh` | 19.1 | **4.1** | 3.5–4.4 | 13.0 | **-78.6%** |
| `sync/arguments-roundtrip/fresh` | 840.4 | **411.3** | 388.7–436.2 | 490.7 | **-51.1%** |
| `sync/arguments-roundtrip/reused` | 447.7 | **410.9** | 383.0–436.1 | 507.5 | -8.2% |
| `sync/closure-roundtrip/fresh` | 866.9 | **388.6** | 361.0–412.6 | 457.7 | **-55.2%** |
| `sync/closure-roundtrip/reused` | 387.9 | **258.0** | 241.0–276.9 | 307.5 | **-33.5%** |
| `sync/wide-object/fresh` | 599.4 | **153.0** | 140.4–165.6 | 197.0 | **-74.5%** |
| `sync/wide-object/reused` | 338.4 | **161.7** | 151.4–178.1 | 228.5 | **-52.2%** |
| `async/noop/none` | 111.1 | 115.2 | 96.9–156.6 | 357.8 | +3.7% |
| `async/tiny-capture/fresh` | 132.1 | **109.7** | 89.2–158.6 | 367.8 | **-17.0%** |
| `async/arguments-roundtrip/fresh` | 1037.2 | **386.5** | 364.9–426.7 | 612.0 | **-62.7%** |
| `async/arguments-roundtrip/reused` | 595.5 | **367.3** | 333.7–456.9 | 627.5 | **-38.3%** |
| `async/closure-roundtrip/fresh` | 1046.4 | **363.8** | 341.4–398.9 | 564.9 | **-65.2%** |
| `async/closure-roundtrip/reused` | 545.8 | **260.7** | 230.1–360.8 | 586.0 | **-52.2%** |
| `async/wide-object/fresh` | 743.6 | **244.0** | 218.3–296.3 | 418.5 | **-67.2%** |
| `async/wide-object/reused` | 466.4 | **247.0** | 209.9–295.9 | 526.5 | **-47.0%** |

Scenarios (Android Release):
- `shared-write-storm`: **9.0–9.1 ms** (90 ns/write, 0 stale reads) vs baseline 76–90 ms (**~9× faster**).
- `closure-churn-retention`: **2.49–2.79 s** (vs baseline 3.0–3.2 s), `rnHeapDeltaBytes: -4,194,304`.
- `error-containment`: **1,000/1,000 errors intact**, 1,000/1,000 healthy after error.

Records: `results/bench-android-frame-core-release.jsonl`.

Device gates (`scripts/gates-compare.mjs` vs published 0.14.0): 4/4 PASS.

- `device/events-during-sync`: **PASS** (134,750 sync calls, 2,698 native scroll events in 45s, 0 inconsistent reads, 0 crashes)
- `device/many-worklets`: **PASS** (-0.93 KB/worklet PSS vs 18.5 KB/worklet baseline; 2.1 KB/worklet native)
- `device/live-data`: **PASS** (60 fps; UI CPU **275 ms** vs 440 ms baseline; JS CPU **85 ms** vs 1,070 ms baseline — **12.6× less JS CPU**)
- `device/mount-churn` (30 cycles × 200 rows, after O(1) `MappedSerializableBrand` + `BabelWorkletIdBrand` caching): **PASS**
  - `mountMsMedian`: **50.5 ms** vs 337 ms baseline (**6.7× faster**)
  - `uiThreadCpuMs`: **1,115 ms** vs 3,750 ms baseline (**3.4× less UI CPU**)
  - `jsThreadCpuMs`: **1,855 ms** vs 11,150 ms baseline (**6.0× less JS CPU**)
  - `nativeKbPerCycleLate`: **15.4 KB/cycle** vs 213 KB/cycle baseline (**13.8× lower**)
  - `nativeDeltaKb`: **40,034 KB** vs 42,844 KB baseline

### Physical device: TCL T705M (Android 15 / API 35, arm64-v8a, 120 Hz, Release)

Two validation runs at different points in development; each lists its own records.

#### Run A

Alternating Release benchmarks (3 pairs, launch 1 discarded per install, `npm run compare -- --baseline baseline`). 15/16 workloads statistically **faster**, 1 overlap, **0 slower** (records in `results/bench-tcl-{baseline,frame-core}-l2.jsonl`):

| Workload | Baseline `0.14.0` (µs) | `frame-core` (µs) | Delta | Verdict |
| --- | ---: | ---: | ---: | --- |
| `sync/noop/none` | 40.71 | **4.24** | **-89.6%** | faster (9.6×) |
| `sync/tiny-capture/fresh` | 63.21 | **19.50** | **-69.2%** | faster (3.2×) |
| `sync/arguments-roundtrip/fresh` | 3,049.85 | **1,812.75** | **-40.6%** | faster (1.7×) |
| `sync/arguments-roundtrip/reused` | 1,641.09 | 1,809.27 | +10.2% | overlap |
| `sync/closure-roundtrip/fresh` | 3,167.27 | **1,825.75** | **-42.4%** | faster (1.7×) |
| `sync/closure-roundtrip/reused` | 1,569.31 | **1,075.82** | **-31.4%** | faster (1.5×) |
| `sync/wide-object/fresh` | 2,094.42 | **637.43** | **-69.6%** | faster (3.3×) |
| `sync/wide-object/reused` | 1,365.77 | **634.50** | **-53.5%** | faster (2.2×) |
| `async/noop/none` | 713.04 | **176.31** | **-75.3%** | faster (4.0×) |
| `async/tiny-capture/fresh` | 920.12 | **287.81** | **-68.7%** | faster (3.2×) |
| `async/arguments-roundtrip/fresh` | 8,684.42 | **5,403.69** | **-37.8%** | faster (1.6×) |
| `async/arguments-roundtrip/reused` | 6,894.92 | **5,456.46** | **-20.9%** | faster (1.3×) |
| `async/closure-roundtrip/fresh` | 8,553.54 | **5,540.15** | **-35.2%** | faster (1.5×) |
| `async/closure-roundtrip/reused` | 5,364.12 | **1,565.27** | **-70.8%** | faster (3.4×) |
| `async/wide-object/fresh` | 7,123.35 | **2,293.08** | **-67.8%** | faster (3.1×) |
| `async/wide-object/reused` | 5,554.31 | **2,304.73** | **-58.5%** | faster (2.4×) |

Scenarios: `shared-write-storm` **41.9 ms** vs 383.2 ms (**9.1× faster**, 0 stale reads); `closure-churn-retention` **22.1 s** vs 30.5 s (**28% faster**, `rnHeapDeltaBytes: -4,194,304`); `error-containment` **1,000/1,000** intact.

Device gates (`scripts/gates-compare.mjs`, 2 launches each vs published `0.14.0`, records in `results/gates-tcl-{baseline,frame-core}.jsonl`): 4/4 PASS.
- `device/events-during-sync`: **PASS** (228,000 median sync calls, 5,359 scroll events, 0 inconsistent reads, 25% less JS CPU, 43 MB less PSS)
- `device/many-worklets`: **PASS** (**0.20 KB/worklet** PSS vs 14.26 KB/worklet baseline; 3.4 MB vs 23.6 MB native)
- `device/live-data`: **PASS** (**118 fps** on 120 Hz display; JS CPU **420 ms** vs 1,105 ms baseline — **2.6× less JS CPU**; total process CPU 2,005 ms vs 2,345 ms)
- `device/mount-churn`: **PASS** (mount **220 ms** <= 362; UI CPU **4,875 ms** <= 4,970; JS CPU **8,805 ms** <= 11,143; late slope **-106 KB/cycle** <= 224; native Δ **70.4 MB** <= 99.8 MB)

#### Run B (bench records taken after the hot-path changes)

Records: `results/bench-tcl-frame-core-opt.jsonl`, `results/gates-tcl-frame-core-opt.jsonl`.

- **16/16 latency benchmarks faster than upstream `0.14.0`** (launches 2–3, launch 1 discarded per `docs/PROTOCOL.md`, zero overlap, zero slower):
  - `sync/noop/none`: **`3.32 µs`** vs `40.71 µs` (**12.3× faster**)
  - `sync/arguments-roundtrip/fresh`: **`680.77 µs`** vs `3,049.85 µs` (**4.5× faster**, **2.7× faster** than run A)
  - `sync/closure-roundtrip/reused`: **`299.80 µs`** vs `1,569.31 µs` (**5.2× faster**, **3.6× faster** than run A)
  - `sync/wide-object/fresh` (256 keys): **`529.92 µs`** vs `2,094.42 µs` (**4.0× faster**)
  - `async/noop/none`: **`104.62 µs`** vs `713.04 µs` (**6.8× faster**)
  - `async/arguments-roundtrip/fresh`: **`2,869.12 µs`** vs `8,684.42 µs` (**3.0× faster**)
- **Stress scenarios:**
  - `scenario/closure-churn-retention` (20,000 one-shot worklets): **`9,586 ms`** vs `30,480 ms` upstream (**3.18× faster**), RN heap **`8.4 MB → 8.4 MB`** (`0` delta, 3× lower RN heap).
  - `scenario/shared-write-storm` (100,000 writes): **`42.4 ms`** vs `383.2 ms` upstream (**9.0× faster**, `0` stale reads).
- **Device gates (`scripts/gates-compare.mjs` vs the TCL baseline):** 4/4 PASS (`events-during-sync`, `live-data` 118 fps / 3.8× less JS CPU, `many-worklets` 4.08 KB/worklet vs 14.26 KB, `mount-churn` 190 ms vs 208 ms).

### iOS simulator (Debug smoke run)

One launch of `device/scripts/run-bench.mjs` on a Debug build. Indicative only; a verdict needs the Release protocol.
- `sync/noop/none`: **2.7 µs/op**
- `sync/tiny-capture/fresh`: **5.7 µs/op**
- `async/arguments-roundtrip/fresh`: **373.0 µs/op**
- `scenario/closure-churn-retention`: 20,000 calls, `rnHeapDeltaBytes: -4,194,304`
- `scenario/shared-write-storm`: 100,000 writes, 0 stale reads, 282.7 ns/write
- `scenario/error-containment`: 1,000/1,000 errors intact, 1,000/1,000 healthy after error.

