# host-jsi: desktop Hermes/JSI harness

Level 2 of the test levels (`AGENTS.md`): run a C++ core on **real Hermes runtimes on real threads** on the Mac, without a simulator. Fast to rebuild, debuggable with lldb, and the same JS workloads and result schema as the Node harness and the device app.

## Pieces

| Path | What |
| --- | --- |
| `include/bench/Core.h` | The interface a core implements: install `globalThis.__core` (`createRuntime`, `destroyRuntime`, `runSync`, `runAsync`, `makeSharedNumber`, `stats`) into the host's main runtime, using `HostServices` (`postToMain`, `makeRuntime`). |
| `src/main.cpp` | The host: an RN-like main Hermes runtime with a run loop on the main thread, `performance.now`, `gc`, `__emit`/`__log`/`__done`, and the driver bundle. |
| `reference-core/` | Clean-room reference core: one Hermes runtime per worker thread with a FIFO queue, values copied as a C++ tree on every call (no caching), code compiled once per runtime, shared numbers as host objects over `std::atomic<double>`. The baseline, not a model of any shipped implementation. |
| `js/driver.js` | Workload matrix and scenarios (same as `src/workloads` and `device/app/bench`). |
| `scripts/run.mjs` | Bundles the driver with the shared TS modules, runs the binary, writes JSONL. |

Hermes is the **prebuilt macOS `hermesvm.framework` from the device app's CocoaPods install** (`device/app/ios/Pods/hermes-engine/destroot`, version 260318099.0.5): the same engine build the iOS app runs. Run `pod install` in `device/app/ios` first, or set `-DHERMES_DESTROOT`.

## Contract v2 and the regression gates

`include/bench/Core.h` v2 adds what the gates in `docs/GATES.md` need, without breaking v1 cores:

- `__core.uiRuntime()` and `__core.makeWorklet(code, captures)`: nestable worklet values.
- `Core::runNative(id, fn)`: native code on a runtime's home thread, the way Reanimated uses the UI runtime.
- `HostServices::makeRuntimeWith(RuntimeOptions)`: a core states the compile mode it needs. `PlatformDefault` is lazy, like a typical Android Hermes release build.

`node host-jsi/scripts/run.mjs --gates [--build-dir host-jsi/build/<core>]` runs the four desktop gates. It starts the host with `--detect-concurrency`, which wraps every runtime to report two threads inside it at once, and writes `{"type":"gate"}` records. `scripts/gates-compare.mjs` decides them against the reference core. Every runtime the host creates has a `gc()` global and `HermesInternal`, and the driver gets `__host.memory()`, `__host.concurrency()` and `__host.nativeStress()`.

## Build and run

Run from the repo root unless noted. CMake 3.22+ and Ninja (Android SDK's CMake works: `export PATH=$HOME/Library/Android/sdk/cmake/3.22.1/bin:$PATH`).

```bash
(cd host-jsi && cmake --preset release && cmake --build --preset release)   # reference core (presets live in host-jsi/)
node host-jsi/scripts/run.mjs --preset release --launches 3                # → results/hostjsi-reference-jsi-release-*.jsonl

# A candidate core: a directory whose CMakeLists.txt defines static library `bench_core`
cmake -S host-jsi -B host-jsi/build/cpp-skeleton -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBENCH_CORE=$PWD/candidates/cpp-skeleton/host
cmake --build host-jsi/build/cpp-skeleton
host-jsi/build/cpp-skeleton/host-jsi-bench --bundle host-jsi/build/bundle.js --args '{"samples":20,"warmup":5}'
```

(Run `scripts/run.mjs` once first; it writes `build/bundle.js`.)

## Reference baseline (2026-12-01, Apple Silicon, Release, launches 2–3 pooled)

| Workload | µs/op | | Workload | µs/op |
| --- | ---: | --- | --- | ---: |
| sync/noop | 7.1 | | async/noop | 8.5 |
| sync/tiny-capture (fresh) | 7.8 | | async/tiny-capture (fresh) | 9.7 |
| sync/arguments-roundtrip (fresh / reused) | 123.6 / 122.6 | | async/arguments-roundtrip (fresh / reused) | 120.5 / 121.0 |
| sync/closure-roundtrip (fresh / reused) | 122.7 / 123.1 | | async/closure-roundtrip (fresh / reused) | 120.8 / 121.2 |
| sync/wide-object (fresh / reused) | 110.9 / 110.4 | | async/wide-object (fresh / reused) | 111.9 / 112.1 |

Scenarios: 0 stale reads in the shared-number storm, 1,000/1,000 errors intact, 0 live handles and 0 pending promises after 20,000 one-shot worklets. A/A launches 2 vs 3: mean |Δ| 2.9%, max 13.1%.

Not comparable with device numbers (different CPU, and this core never caches); compare cores against each other here, and against the baseline on devices.

## Sanitizers (ASan + UBSan, TSan)

```bash
brew install llvm                                    # keg-only; >= 23 has the fix below
(cd host-jsi && cmake --preset tsan && cmake --build --preset tsan)
node host-jsi/scripts/run.mjs --preset tsan --samples 20 --warmup 5 --timeout-s 1200
(cd host-jsi && cmake --preset asan && cmake --build --preset asan)
node host-jsi/scripts/run.mjs --preset asan --samples 20 --warmup 5
```

`run.mjs` counts `WARNING: ThreadSanitizer`, `ERROR: AddressSanitizer` and UBSan `runtime error:` lines in stderr, saves stderr next to the results, and exits non-zero if there are any.

**Why Homebrew LLVM, not Xcode's clang.** macOS 26.4's dyld changed `dyld_shared_cache_iterate_text` to call `malloc` and `dispatch_once`, which the sanitizer runtimes reach during their own startup. With Xcode 26.3 or older, ASan then hangs before `main` and TSan crashes before `main`, even for a hello-world (Xcode 26.4 release notes, known issue 171762808; upstream fix: LLVM PR #182943, "Adopt `_dyld_get_dyld_header`"). The `asan`/`tsan` presets therefore use `/opt/homebrew/opt/llvm/bin/clang++` (23.1.6 verified) with the **system** `libc++` (ABI-compatible with the prebuilt Hermes) and Apple's `ar`/`ranlib`. Xcode 26.4+ also works if you prefer to change the presets back.

**Binary allowlisting (e.g. Santa):** Homebrew's `clang-23` may need approval. Its `llvm-ar` and `dsymutil` may be blocked too; the presets avoid both (Apple `ar`, separate compile and link steps).

**Result (2026-12-01):** the reference core runs all 19 workloads and scenarios under TSan and under ASan + UBSan with 0 reports. Hermes itself is prebuilt and not instrumented, so races inside the engine are out of scope; races between a core's threads and its use of JSI are in scope.
