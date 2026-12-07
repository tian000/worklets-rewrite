# Regression gates

Fifteen checks (7 desktop, 8 device) that every candidate must pass besides the upstream suites. Each one is implementation-agnostic: it uses only what any `react-native-worklets` must provide (the JS API, the `StableApi.h` surface Reanimated uses, the desktop `__core` contract) plus measurements the harness takes from outside (crashes, process memory, Hermes' own counters, per-thread CPU, frame times).

The upstream suites check behaviour one test at a time on a quiet app. They never:

- deliver native events while another thread makes a synchronous call,
- send 1,500 distinct worklets,
- re-send the same deep worklet graph hundreds of times, or
- measure memory.

Real apps do all four. An implementation can pass every suite and still crash on launch, double an app's memory, slow down every screen that mounts animated components, or leak every shared value. Each gate targets one of those failure classes.

## The gates

| Gate | Catches | How it decides |
| --- | --- | --- |
| `desktop/native-access-during-sync` | Two threads inside one runtime. Reanimated calls the UI runtime directly from the main thread (it delivers every native event that way) while the JS thread may be inside a synchronous call. Overlap corrupts Hermes' GC state, and the app crashes. | The host wraps every runtime it creates in a detector. The gate fails on the first overlap, with both stacks, or when the process dies. |
| `desktop/many-worklets` | Per-worklet memory: 1,500 distinct worklets run once on the UI runtime. Compiling each worklet lazily, or with `evaluateJavaScript`, keeps over 100 KB per worklet alive (see "Engine facts" below). | Live process memory after GC, per worklet. Relative to the reference core, plus an absolute backstop. |
| `desktop/resend-shared-graph` | Rebuilding captured worklets on every send: a new outer worklet per call that captures the same 21-worklet graph. That's what Reanimated does on every render (a new style mapper capturing its shared helpers). | Bytes the **target** runtime allocates per send (Hermes counters), against a freshly built graph. Deterministic, not timing. |
| `desktop/long-session-retention` | Growth in long sessions: 2,000 one-shot worklets with fresh data, each capturing the shared graph. | The UI runtime's live JS heap after GC, and native memory, must level off (slope over the second half). |
| `desktop/code-cache-after-gc` | Weak-only compiled code caches: 60 distinct worklets run once, dropped and GC'd on both runtimes, then re-created with the same code (virtualized list remount). | Target-runtime allocation and latency on remount vs cold compile (`remountToColdBytes`, `remountMsPerWorklet`). |
| `desktop/external-memory-pressure` | Missing `setExternalMemoryPressure` on native handles: 40 rounds creating a 1 MiB captured payload worklet and discarding the JS handle without calling `gc()`. | Native memory (`endMallocDeltaKb`, `peakMallocDeltaKb`) without manual GC: Hermes must reclaim discarded native payloads automatically. |
| `desktop/large-data-tick-churn` | Per-node C++ allocation churn and repeated `PropNameID` lookups on structured object arrays: 40 ticks of 300 OHLCV candle objects (`{ t, o, h, l, c, v }`). | Latency per tick (`msPerTick`), UI-runtime allocations (`targetBytesPerTick`), and post-GC native retention. |
| `device/events-during-sync` | The same overlap with real Reanimated: `useAnimatedScrollHandler` driven every frame (native events on the main thread) while the JS thread loops `runOnUISync`. | No crash (process alive, crash buffer empty), events delivered, no inconsistent reads. |
| `device/many-worklets` | Per-worklet memory on the device, through real `runOnUI`. | Process PSS and native heap per worklet, measured by the driver from outside, relative to the published package. |
| `device/mount-churn` | Mount cost and leaks: 200 `useAnimatedStyle` rows whose styles capture a shared helper graph, mounted and unmounted 30 times. Each row also creates shared values, so a lifetime bug in shared values shows up here. | Mount time, UI- and JS-thread CPU, total native growth, and the **late slope**, all relative to the published package. The late slope is native memory per cycle from cycle 10 to 30, after GC: a leak keeps climbing, while a heap that is still sizing itself levels off. |
| `device/live-data` | Throughput with data flowing: 20 views fed new arrays through shared values 4 times a second, with a UI-thread frame meter. | fps, UI- and JS-thread CPU, relative to the published package. |
| `device/code-cache-after-gc` | Compiled worklet code evicted by GC across virtualized unmount/remount on real Hermes. | UI-runtime allocation ratio (`remountToColdUiBytes`) and `remountMs` after RN + UI GC, relative to the published package. |
| `device/external-memory-pressure` | Discarded `createSerializable` native payloads piling up in Native Heap because Hermes doesn't see their native byte size (30 rounds of 100×100 object arrays without manual `gc()`). | `beforeGc.nativeDeltaKb` (catches delayed reclamation) and `afterGc.nativeDeltaKb` (catches leaks), relative to the published package. |
| `device/large-data-tick-churn` | Structured OHLCV object-array live ticks: 20 views fed fresh 300-candle `{ t, o, h, l, c, v }` arrays every 250 ms for 10 s. | fps, `p95FrameMs`, `nativeDeltaKb`, UI- and JS-thread CPU, relative to the published package. |
| `device/warm-cache-and-roundtrip` | Warm `createSerializable` cache-hit overhead (JS functions and plain objects) and steady `scheduleOnUI` ↔ `scheduleOnRN` round-trip latency (e.g. unconditional stack capture or double-wrapping). | `warmHitJsFnUs`, `warmHitPlainUs`, and `roundTripUs` medians, relative to the published package. |

The opt-in diagnostic `device/mount-churn-curve` (run it with `--only mount-churn-curve`) runs 40 cycles sampled every 5. It records each runtime's live JS heap from Hermes' counters, plus `__workletsModuleProxy.__debugStats()` if an implementation exposes one. Use it to tell a leak from garbage and to find which runtime holds it.

Rules and thresholds live in `compat/gates.json`. Relative rules compare medians across launches as `candidate <op> factor × baseline + slack`. Desktop gates compare against the reference core, device gates against the published `react-native-worklets` on the same device.

## Running them

### Desktop (seconds)

```bash
export PATH=$HOME/Library/Android/sdk/cmake/3.22.1/bin:$PATH
(cd host-jsi && cmake --preset release && cmake --build --preset release)          # reference core
node host-jsi/scripts/run.mjs --gates --launches 2 --out results/gates-desktop-reference.jsonl
cmake -S host-jsi -B host-jsi/build/<candidate> -G Ninja -DCMAKE_BUILD_TYPE=Release -DBENCH_CORE=$PWD/candidates/<candidate>/host
cmake --build host-jsi/build/<candidate>
node host-jsi/scripts/run.mjs --gates --build-dir host-jsi/build/<candidate> --launches 2 --out results/gates-desktop-<candidate>.jsonl
node scripts/gates-compare.mjs --candidate results/gates-desktop-<candidate>.jsonl --baseline results/gates-desktop-reference.jsonl
```

`--gates` turns on the host's concurrency detector (`--detect-concurrency`). It runs on the sanitizer presets too: `--preset tsan` or `--preset asan`, with smaller sizes through `--gate-args '{"rounds":600,"worklets":500}'`.

Sanitizer builds inflate memory and replace malloc, so their memory checks are recorded but not judged. Judge memory on release builds; with `--build-dir`, add `"sanitizer":true` to `--gate-args`. The reference core runs the gates under TSan with no races and no concurrency violations.

### Device (minutes)

See "Device gates" in `device/README.md`. In short:
- Set `device/app/runtime-tests.config.json` to `{"library":"gates"}`.
- Build Release for the baseline and for the candidate (`device/scripts/use-impl.mjs`).
- Run `node device/scripts/run-gates.mjs --platform android --impl <label> --launches 3` for each, one driver at a time (port 8082).
- Compare with `scripts/gates-compare.mjs`. Add `--partial` when you ran only some gates.

On the emulator, CPU and timing vary up to 3× between launches, so judge device gates on medians of 3 or more launches. The CPU and time rules are deliberately wide.

## The desktop contract the gates need (`host-jsi/include/bench/Core.h`, v2)

- **`__core.uiRuntime()`:** the core's UI runtime.
- **`__core.makeWorklet(code, captures)`:** a worklet value that may be captured by other worklets and sent many times, the shape of a Babel-plugin worklet.
- **`Core::runNative(id, fn)`:** run `fn` on the thread where native libraries use that runtime, with the runtime as `getJSIRuntimeFromWorkletRuntime` returns it.
- **Runtimes come from the host:** use `HostServices::makeRuntime` / `makeRuntimeWith(RuntimeOptions)`. A core states the compile mode it needs instead of building runtimes itself. That is what lets the host detect concurrency and apply realistic engine defaults.
- **`PlatformDefault` compile mode:** compiles lazily, like the Android Hermes build production apps ship. `--default-compile` changes it.

A core that lacks a v2 piece fails the gate that needs it, with the reason. Cores written for v1 still build.

## How the gates were validated

- **The reference core passes all four desktop gates,** so each one can be satisfied by a simple correct implementation.
- **Each gate was checked against deliberately broken implementations that reintroduce its failure class:**
  - an unguarded runtime crashes with the detector naming the overlap;
  - lazy compilation fails `many-worklets` at about 180 KB per worklet;
  - no per-runtime worklet cache fails `resend-shared-graph` at 100% of a fresh graph's allocation;
  - a retained decoded worklet per send fails `long-session-retention`;
  - a native ownership cycle on shared values fails `mount-churn` on its late slope.
- **One blind spot:** on the device app's Hermes (RN 0.88), lazy compilation does not keep compiler state per module, so `device/many-worklets` can't catch it. The desktop gate does, because the host makes the platform default lazy on purpose.

## Reference numbers (published `react-native-worklets@0.14.0`)

Android emulator `bench-api35`, device app on RN 0.88.1. Records are in `compat/gates-validation/`.

| Gate | Published 0.14.0 |
| --- | --- |
| `events-during-sync` | about 119k sync calls in 45 s, 0 inconsistent reads |
| `many-worklets` | 18.5 KB per worklet |
| `mount-churn` (30 cycles, 3 launches) | mount 337 ms (median), late slope 213 KB per cycle, total native growth 43 MB |
| `live-data` | 60 fps |
| `mount-churn-curve` (40 cycles) | native memory levels off at about 41 MB; UI live heap about 1.5–2 MB |

Desktop reference core (3 launches): 2.6 KB per worklet; re-sending a shared graph allocates 13% of a fresh one; UI live heap flat over 2,000 rounds. The metrics are deterministic to three digits across launches, except footprint (about ±2 KB per worklet with page reuse).

## Engine facts the gates rely on

- **On Hermes, `evaluateJavaScript` keeps about 127 KB alive per small module whatever the compile mode.** `prepareJavaScript` + `evaluatePreparedJavaScript` keeps about 4 KB with eager compilation, and about 166 KB with lazy compilation. Measured on desktop Hermes with 1,500 one-function modules.
- **Timing is a weak signal for "does the target re-materialize captured worklets".** A re-materializing implementation can be several times slower per send and still look only moderately cheaper than a fresh graph. Hermes' allocation counter in the target separates the cases cleanly.
- **Malloc alone misses JS-heap leaks.** A leak of JS objects shows up in the runtime's live heap and in the process footprint, not in malloc.
