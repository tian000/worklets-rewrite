# frame-core

A clean-room, drop-in C++20 implementation of `react-native-worklets` 0.14 (`StableApi.h` 0.12.1) that runs unmodified Reanimated 4.8.0 on iOS and Android.

## Architecture & Module Layout

- **`Common/cpp/worklets/StateMachines/`** — 6 explicit C++ state machines mirroring the 7 TLC-verified TLA+ models in `specs/` (`RuntimeLifecycleMachine.h`, `RuntimeOwnershipMachine.h`, `ReleaseQueueMachine.h`, `AsyncCallMachine.h`, `ShareableHostMachine.h`, `RunLoopMachine.h`).
- **`Common/cpp/worklets/Core/`** — focused core modules compiled with `-Wall -Wextra -Werror -Wthread-safety -Wswitch-enum -Wshadow -Wimplicit-fallthrough`:
  - `ThreadSafety.h` — Clang Thread Safety Analysis wrappers (`Mutex`, `MutexLock`, `FC_GUARDED_BY`, `FC_REQUIRES`, `FC_EXCLUDES`, `FC_ASSERT`).
  - `GuardedRuntime.h` — exclusive-ownership `jsi::Runtime` wrapper (P2) owning `RuntimeMaterializationCache` and weak `WorkletRuntime` back-pointer (zero global lock on hot paths).
  - `Frame.h` & `FrameCodec.cpp` — immutable flat `Frame` codec, eager `prepareJavaScript` + strong `codeCache` (P4), per-runtime return-by-value `PropNameID` cache, zero-copy `OwnedMutableBuffer`, lazy copy-on-read `LazyFrameObjectHostObject` (`> 32` keys), `setExternalMemoryPressure`.
  - `Synchronizable.cpp` — `SynchronizableCell` & `SharedNumberCell` JS bindings.
  - `Shareable.cpp` — `ShareableCell` host/guest proxy bindings (P3 one-way ownership).
  - `RemoteFunctions.cpp` — remote function registry & `ReleaseQueueMachine` owner-thread draining.
  - `FrameCoreEngine.h` / `FrameCoreEngine.cpp` — engine lifecycle, UI/worker runtimes, `installProxyOnRuntime`.
  - `UIRunLoop.h`, `WorkletRuntimeEngine.h`, `RuntimeRegistry.h` — UI run loop, worker runtime engine, runtime pointer registry.
- **`Common/cpp/worklets/Compat/`** — `StableApi.h` / `StableApi.cpp` (0.12.1 ABI for unmodified Reanimated 4.8.0).
- **`src/`** — JS API (92 exports passing `check-surface`, pure-JS `WeakMap`/`WeakRef` warm cache hits, direct `scheduleOnUI`).
- **`apple/` & `android/`** — iOS `RNWorklets` CocoaPod and Android `:react-native-worklets` prefab (auto-detects RN 0.86 `libhermes` and RN 0.88 `hermes-engine::hermesvm`).
- **`host/`** — `host-jsi` desktop harness adapter.
- **`tests/`** — fast C++ unit tests (`StateMachineTests.cpp`, `CoreRuntimeTests.cpp`) runnable under Release, ASan+UBSan, and TSan.
- **`scripts/vendor.mjs`** — builds a standalone vendored tarball/folder (bundling `types/` and clean-room `babel-plugin/`) for external apps.

See **`STYLE.md`** for coding style ([TigerStyle](https://github.com/tigerbeetle/tigerbeetle/blob/main/docs/TIGER_STYLE.md)) and JSI safety rules, and **`NOTES.md`** for design notes and benchmark/gate results.

## Build & Verify

```bash
# JS types, API surface, clean-room, and package checks
npm test
specs/check.sh

# Desktop host-jsi (Release + gates + semantic conformance)
export PATH=$HOME/Library/Android/sdk/cmake/3.22.1/bin:$PATH
cmake -S host-jsi -B host-jsi/build/frame-core -G Ninja -DCMAKE_BUILD_TYPE=Release -DBENCH_CORE=$PWD/candidates/frame-core/host
cmake --build host-jsi/build/frame-core
node host-jsi/scripts/run.mjs --build-dir host-jsi/build/frame-core --only scenario/semantic-conformance,scenario/deep-wide-key-stress --launches 1
node host-jsi/scripts/run.mjs --gates --build-dir host-jsi/build/frame-core --launches 2 --out /tmp/gates-fc.jsonl
node scripts/gates-compare.mjs --candidate /tmp/gates-fc.jsonl --baseline results/gates-desktop-reference.jsonl

# Device app (iOS / Android)
node device/scripts/use-impl.mjs frame-core
# rebuild native app, run device/scripts/run-suites.mjs / run-gates.mjs / run-bench.mjs
node device/scripts/use-impl.mjs baseline

# Standalone vendor bundle for an external app
node candidates/frame-core/scripts/vendor.mjs --out /tmp/frame-core-vendor --version 0.14.0-frame-core.0
```
