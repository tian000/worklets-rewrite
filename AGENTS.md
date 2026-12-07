# Agent guide: worklets-rewrite-bench

This repo is for rewriting `react-native-worklets` (the engine under Reanimated) as a **clean-room, drop-in replacement**, and for proving the result is compatible and faster with honest measurements. Read this whole file before changing anything.

## Start here

- **The goal:** a candidate package named `react-native-worklets` that the published, unmodified Reanimated 4.8.0 runs on, passes the upstream test suites at the baseline counts, and beats the baseline on device benchmarks.
- **Doing the rewrite? Read `docs/PRINCIPLES.md`, then `docs/REWRITE-HANDOFF.md`:** the constraints any design must meet (explicit, specified state machines; no raw runtime handed out; one-way references; compile once; materialize once), then the architecture brief (scope, proposed design, build-up order with gates, experiments, how to unblock yourself).
- **Protocols are specified before they are coded:** `specs/` holds TLA+ models checked by `specs/check.sh` (TLC on the installed JDK). `specs/runtime-lifecycle/` is the template.
- **The starting point for a C++ rewrite:** `candidates/cpp-skeleton/` (read its README). It already builds, and Reanimated already compiles and links against it on iOS and Android; every API throws "not implemented".
- **What "done" means beyond the suites:** `docs/GATES.md`. Fifteen implementation-agnostic regression gates (7 desktop + 8 device: concurrency with native code, memory per worklet, re-sending captured worklet graphs, long-session growth, code-cache after GC, external memory pressure, large-data tick churn, and their device versions). A candidate that passed every suite still crashed and was slow in a real production app; these gates catch those bugs.
- **What "compatible" means:** `docs/INTERFACE.md` (JS exports, Babel plugin output, runtime globals, the C++ `StableApi.h` and build integration Reanimated needs).
- **Why rewrite and what to change:** `docs/DESIGN.md` (bug families from production incidents and upstream issues, and the proposed design).
- **This is a from-scratch rewrite:** start from `candidates/cpp-skeleton/`.

## Hard rules

1. **Clean-room implementation, same interface.** This repo must not contain any of the original `react-native-reanimated` / `react-native-worklets` **implementation**.
   - Do not copy, paste, translate or closely paraphrase implementation code (runtime, serialization, native modules, Babel plugin internals) from `software-mansion/react-native-reanimated`. Don't read upstream implementation source to write yours.
   - The **public interface may match upstream**: exported names, signatures, types and observable behaviour, so a candidate is a drop-in replacement. When behaviour isn't documented, observe it black-box (run the published package on inputs and record outputs, as `packages/worklets-babel-plugin/README.md` describes).
   - **Upstream tests may be used** for compatibility, with attribution, from the pinned submodule or `compat/`. The published npm packages may be used unmodified as the baseline.
   - `npm run check:clean-room` (part of `npm test`) enforces the mechanical parts. Never commit with it failing.
2. **Compatibility before numbers.** A candidate's benchmark results don't count until it passes its level's behaviour tests: `BACKEND=<name> npm test` (Node), the desktop driver's scenarios and the desktop gates (host-jsi), the upstream suites at `compat/BASELINE.md` counts and the device gates (device). Gates are decided by `scripts/gates-compare.mjs` against the reference core (desktop) or the published package (device). Don't weaken a test or a gate threshold to make a candidate pass; if one is wrong, fix it in its own commit with the reason.
3. **No claims beyond the data.** Follow `docs/PROTOCOL.md`. Node and desktop numbers are for iterating; device numbers decide. Report distributions and the `compare` verdict, including "overlap" (inconclusive). Discard the first device launch; simulator/emulator differences under ~15% are noise.
4. **One idea per candidate.** `candidates/<name>/` with a `NOTES.md` (template in `candidates/_template/NOTES.md`): hypothesis first, then code, then results.

## Test levels

| Level | Where | Use it for | Status |
| --- | --- | --- | --- |
| 1. Node | `src/`, `conformance/`, `candidates/<name>/backend.ts` | Design sketches in TS against a simplified explicit-captures contract | Available: reference + worker-thread baseline, 27 behaviour tests |
| 2. Desktop Hermes/JSI | `host-jsi/` | C++ cores on real Hermes runtimes and threads, no simulator; lldb | Available: reference core + baseline; candidates via `-DBENCH_CORE`; ASan+UBSan and TSan presets (Homebrew LLVM 23; reference core clean under both) |
| 3. Simulator / emulator | `device/` | The real thing: upstream suites, Reanimated on top, Release benchmarks | Available: baseline suites green, Release benchmarks, implementation switch |
| 4. Physical devices | `device/` | Go/no-go | Available: `frame-core` validated on TCL T705M (Android 15, arm64-v8a): 4/4 gates PASS, 16/16 Release benchmarks faster than upstream 0.14.0 |

Upstream is pinned in `third_party/reanimated` (tag 4.8.0; `docs/UPSTREAM-PIN.md`). Only `compat/` and `device/` may reference it.

## The loop for a C++ candidate

```bash
# 0. One-time
npm install && npm run submodules
(cd device/app && npm install && cd ios && LANG=en_US.UTF-8 LC_ALL=en_US.UTF-8 pod install)

# 0b. Protocol specs (seconds): keep green like npm test
specs/check.sh

# 1. JS surface + types (fast)
npm test -w react-native-worklets                      # tsc + API surface check of candidates/cpp-skeleton

# 2. Desktop: the candidate's C++ on real Hermes (seconds to rebuild)
export PATH=$HOME/Library/Android/sdk/cmake/3.22.1/bin:$PATH
(cd host-jsi && cmake --preset release && cmake --build --preset release)   # host + reference core
node host-jsi/scripts/run.mjs --preset release                             # writes host-jsi/build/bundle.js + reference results
cmake -S host-jsi -B host-jsi/build/cpp-skeleton -G Ninja -DCMAKE_BUILD_TYPE=Release -DBENCH_CORE=$PWD/candidates/cpp-skeleton/host
cmake --build host-jsi/build/cpp-skeleton && host-jsi/build/cpp-skeleton/host-jsi-bench --bundle host-jsi/build/bundle.js
# Sanitizers for a candidate: add -DSANITIZER=thread (or address) -DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++ -DCMAKE_AR=/usr/bin/ar -DCMAKE_RANLIB=/usr/bin/ranlib
# Regression gates (docs/GATES.md): reference first, then the candidate, then compare
node host-jsi/scripts/run.mjs --gates --launches 2 --out results/gates-desktop-reference.jsonl
node host-jsi/scripts/run.mjs --gates --build-dir host-jsi/build/cpp-skeleton --launches 2 --out results/gates-desktop-cpp-skeleton.jsonl
node scripts/gates-compare.mjs --candidate results/gates-desktop-cpp-skeleton.jsonl --baseline results/gates-desktop-reference.jsonl

# 3. Device: switch the app to the candidate, rebuild natively, run the upstream suites
node device/scripts/use-impl.mjs cpp-skeleton            # back with: use-impl.mjs baseline
cd device/app && npx react-native start --reset-cache    # Metro, in its own terminal
# build + install (device/README.md), then:
node device/scripts/run-suites.mjs --platform ios --udid <UDID> --library worklets --impl cpp-skeleton
node device/scripts/run-suites.mjs --platform android --library reanimated --impl cpp-skeleton

# 3b. Device gates (Release builds, app in "gates" mode; device/README.md "Device gates"), baseline and candidate
node device/scripts/run-gates.mjs --platform android --impl baseline --launches 2
node scripts/gates-compare.mjs --candidate results/gates-android-<impl>-*.jsonl --baseline results/gates-android-baseline-*.jsonl

# 4. Device benchmarks (Release builds, app in "bench" mode; device/README.md)
node device/scripts/run-bench.mjs --platform ios --udid <UDID> --impl <name> --launches 3
npm run compare -- --baseline baseline results/bench-*.jsonl
```

The suggested build-up order for the skeleton is in its README: JS-only utilities first so the test runner starts, then the install path and UI runtime, then serialization and `runOnUI`/`runOnRuntime*`, then shared values, then the `StableApi.h` functions Reanimated calls.

## Numbers to beat

- **Device suites** (`compat/BASELINE.md`): iOS Worklets 897 passed / 0 failed / 14 skipped, Reanimated 320/0/0; Android Worklets 901/0/10, Reanimated 320/0/0. A candidate must match the passes with zero failures.
- **Device benchmarks** (`docs/DEVICE-BASELINE.md`, Release): sync no-op ≈ 9 µs (iOS simulator) / 11 µs (Android emulator); mixed payload round trip ≈ 0.7–0.9 ms; reused inputs ≈ 2× faster than fresh (the serialization cache).
- **Desktop reference** (`host-jsi/README.md`): sync no-op 7.1 µs, mixed payload ≈ 123 µs (no caching).

## Layout

| Path | What |
| --- | --- |
| `candidates/frame-core/` | Clean-room C++20 `react-native-worklets` implementation: TLA+-verified state machines, `GuardedRuntime`, flat `Frame` codec, `StableApi.h` 0.12.1, `STYLE.md`, C++ unit tests (`tests/`), `scripts/vendor.mjs`, `host/` adapter. |
| `candidates/cpp-skeleton/` | Drop-in `react-native-worklets` package: JS stubs (generated from `surface.json`), `StableApi.h` 0.12.1, RNWorklets pod, Android `:react-native-worklets` prefab, `host/` adapter for host-jsi. |
| `candidates/_template/` | Starting point for a Node-level (level 1) idea. |
| `packages/worklets-api/` | Published 0.14.0 type declarations, `surface.json`, `check-surface.ts`, `enums`. |
| `packages/worklets-babel-plugin/` | Clean-room Worklets Babel plugin; the device app uses it. Matches the published plugin on 581/581 files, as written and after React Compiler / CommonJS pre-passes (`compat/plugin-oracle/`). |
| `host-jsi/` | Desktop harness: `include/bench/Core.h` (core interface), host program, reference core, JS driver, presets. |
| `device/app/` | React Native 0.88.1 app: upstream ReJest suites (`worklets` / `reanimated`) and our benchmarks (`bench`), chosen by `runtime-tests.config.json`. |
| `device/scripts/` | `run-suites.mjs`, `run-bench.mjs`, `run-gates.mjs`, `use-impl.mjs`. |
| `compat/` | Upstream-derived test glue with attribution (`runtime-test-observer`), `BASELINE.md`, `exclusions.json`, `plugin-oracle/`. |
| `src/`, `conformance/` | Level 1: contract, Node backends, workloads, stats, runner, `compare` (`--by-run` for A/A). |
| `native/` | Rust and C++ host templates for representation experiments (counting allocators, shared JSONL). |
| `docs/` | `PRINCIPLES.md`, `REWRITE-HANDOFF.md`, `GATES.md`, `DESIGN.md`, `INTERFACE.md`, `PROTOCOL.md`, `DEVICE-BASELINE.md`, `RESULT-SCHEMA.md`, `UPSTREAM-PIN.md`. |
| `specs/` | TLA+ protocol specs (`<protocol>/Name.tla` + `.cfg`), `check.sh`, `README.md` (required specs, invariants, how C++ mirrors them). |
| `third_party/reanimated` | Pinned upstream (submodule): suites and interface reference only. |
| `scripts/check-clean-room.mjs` | Clean-room enforcement. |
| `scripts/check-candidates.mjs` | Package-shape checks for every candidate (`react-native-worklets/plugin` works, also in `scripts/vendor.mjs` output). |

Other commands: `npm run check:candidates`, `npm run typecheck`, `npm run test:all` (both Node backends), `npm run bench -- --list`, `node compat/plugin-oracle/oracle.cjs [--env development] [--pre react-compiler|commonjs]`, `node packages/worklets-api/scripts/check-surface.ts <entry>`.

## Known traps

- **Binary allowlisting (e.g. Santa):** on managed Macs, unknown binaries may be killed with SIGKILL (exit 137 / "Killed: 9"); `hermesc` and `rust-objcopy` were. Confirm with `santactl fileinfo <path>`, get the binary approved through your organization's process, then `santactl sync`. Don't work around it.
- **CocoaPods** needs `LANG=en_US.UTF-8 LC_ALL=en_US.UTF-8`.
- **Metro** caches transforms: restart with `--reset-cache` after changing the Babel plugin, the Metro config or the implementation.
- **iOS Debug ↔ Release:** undefined `facebook::react::Sealable` / `ShadowNode::getDebugName` at link means the prebuilt React Native core kept the wrong flavor; delete `ios/Pods/{React-Core-prebuilt,ReactNativeDependencies,hermes-engine}` and `ios/build/{rncore,rndeps}-facades`, `pod install`, rebuild.
- **Static feature flags** (`device/app/package.json` → `reanimated` / `worklets`) are compiled in: re-run `pod install` / rebuild after changing them. `RUNTIME_TEST_FLAG` must stay on or 26 tests fail.
- **Android Release** reaches the drivers over `ws://localhost` only because the manifest sets `usesCleartextTraffic="true"` (React Native's Gradle plugin forces the placeholder off).
- **The reload suite** crashed React Native (`Scheduler::uiManagerDidFinishTransaction`) twice right after a Metro restart; it passes otherwise. The suite driver reports an app crash after 30 s without a reconnect.
- **Watch the devices**, not only the driver: `xcrun simctl io <UDID> screenshot`, `xcrun simctl spawn <UDID> launchctl list | grep -i benchapp`, `adb logcat`, `adb exec-out screencap -p`.
- **Sanitizers need Homebrew LLVM (≥ 23), not Xcode 26.3's clang:** macOS 26.4+ dyld breaks Xcode ≤ 26.3 ASan (hangs) and TSan (crashes) before `main`. The `asan`/`tsan` presets already point at `/opt/homebrew/opt/llvm/bin/clang++` with Apple's `ar`; Homebrew's `llvm-ar` and `dsymutil` may be blocked by binary allowlisting.
- **The device app doesn't see code the way real apps do.** It loads our Babel plugin by path, without React Compiler, and its dependencies ship ESM. Real apps reach the plugin through `react-native-worklets/plugin` (added by `babel-preset-expo`), after React Compiler, and over libraries published as CommonJS. Each of the three can break a candidate in a real app while every suite here passes. After touching the plugin or the package layout run `npm test` (includes `scripts/check-candidates.mjs`) and the oracle in all three modes (`--pre react-compiler`, `--pre commonjs`).
- **The plugin oracle compares against whatever `device/app` resolves.** When `device/app` is switched to a candidate, the "published" plugin is ours and every file matches; the oracle now refuses that. Switch back with `use-impl.mjs baseline` or pass `--published <path>`.
- **Expo apps:** `expo-modules-core` compiles against upstream-internal Worklets headers whenever `:react-native-worklets` exists; a clean-room candidate needs its integration disabled (`docs/INTERFACE.md` §4, "Other native consumers").
- **Runtimes must come from the host on desktop.** `host-jsi` creates every runtime (`HostServices::makeRuntime` / `makeRuntimeWith`) so it can detect two threads inside one runtime and apply Android-like engine defaults (lazy compilation). A core that builds its own Hermes runtimes escapes the gates. State compile needs through `RuntimeOptions`.
- **Hermes `evaluateJavaScript` keeps ~127 KB alive per small module** (any compile mode); `prepareJavaScript` + `evaluatePreparedJavaScript` compiled eagerly keeps ~4 KB. Lazy compilation keeps ~166 KB per module. With one module per worklet, this is the difference between +6 MB and +250 MB in an app with 1,500 worklets (`docs/GATES.md`).
- **Desktop semantic checks & interleaved device runs:** `host-jsi/js/driver.js` includes `scenario/semantic-conformance` and `scenario/deep-wide-key-stress` (`--only`), `specs/check.sh` enforces TLC `-coverage 1` (zero dead actions), and `device/scripts/run-bench.mjs` supports `--interleaved` AB/BA runs.

## Lessons learned

- **One owner per value.** Storage that sits *next to* existing objects instead of replacing them costs both time and memory.
- **Serialization is the cost.** On devices a realistic payload costs ~75× a no-op call; caching makes reused inputs ~2× faster and is also what retains memory in long sessions.
- **Count allocations, not just time**, and **measure capture separately** from the round trip.
- **Small captures matter:** a representation that wins on big payloads can lose on the common one-number capture.
- **Language is secondary:** most bug families in `docs/DESIGN.md` are design problems.
- **The suites are not enough.** Passing all of them, TSan-clean, does not rule out a crash on launch (Reanimated calls the UI runtime from the main thread while a sync call may hold it on the JS thread), 2× memory (lazy compilation per worklet), slow mounts (captured worklet graphs rebuilt on every send) or leaked shared values. Each has a gate (`docs/GATES.md`).
- **Implicit state machines hide interleaving bugs TSan can't see.** A lifecycle spread over independent flags lets a `schedule()` that checked before a concurrent `teardown()` start a thread after the runtime was destroyed. Specify protocols first (`specs/`); implement each as one explicit state machine (`docs/PRINCIPLES.md` P1).
- **Native ownership cycles leak forever.** If a shared value's native object and its UI host object own each other through native roots, GC never frees either. Native → JS edges are weak unless one owner outside JS holds them (P3).
- **Measure inside the target runtime when timing is ambiguous.** Hermes' allocation counters (`HermesInternal.getInstrumentedStats()`) separate "rebuilt" from "reused" deterministically where µs/op only differed by 2×.
