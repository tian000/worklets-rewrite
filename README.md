# worklets-rewrite-bench

**A drop-in `react-native-worklets` that runs unmodified Reanimated 4.8.0, passes Reanimated's and Worklets' own test suites at the published baseline counts, and is faster and leaner on device. It also includes the harness that proves it.**

We built this to start a conversation with the Reanimated maintainers. Reanimated is foundational to React Native, and we'd much rather help improve Worklets upstream than maintain a fork. This repository puts every claim behind something you can rerun: upstream's own suites, regression gates for the failures the suites miss, TLA+ models of the concurrency protocols, and benchmark records.

You don't have to adopt the code to get value from it. The [design principles](docs/PRINCIPLES.md) and the [regression gates](docs/GATES.md) are written against the public interface, so they apply to the current implementation as-is.

## Six principles that matter most

[`docs/PRINCIPLES.md`](docs/PRINCIPLES.md) has ten rules. These six prevent the most damaging failures. Each one names the failure, the evidence, and what enforces it.

**1. Serialize natively, in one pass ([P6](docs/PRINCIPLES.md#p6-one-native-representation-per-crossing)).** C++ walks the value graph over JSI and encodes it into one immutable, flat frame per crossing, which the target runtime decodes directly. No serialization logic runs in JS, and no parallel object tree is built.
- *Why:* serialization is the cost. On the published package, a realistic payload costs about 75× a no-op call ([`docs/DEVICE-BASELINE.md`](docs/DEVICE-BASELINE.md)). With live data flowing into many animated views, moving the walk to native saves about a third of the JS thread's CPU.
- *Enforced by:* `device/live-data` and the `host-jsi` payload workloads.

**2. Materialize a value once per runtime ([P5](docs/PRINCIPLES.md#p5-materialize-a-value-once-per-runtime)).** A worklet the target runtime already has is reused, held weakly and keyed by identity, so re-sending a closure costs only its new parts.
- *Why:* Reanimated creates a new style closure on every render, and each one captures the same deep graph of helper worklets (10–14 levels). Rebuilding that graph on every send costs about 1 s of UI-thread decoding when a screen with many animated components mounts, which users feel as tap latency.
- *Enforced by:* `desktop/resend-shared-graph`, which counts the bytes the target allocates per send, and `device/mount-churn`. In `frame-core`, mounting 200 animated rows takes 50.5 ms against 337 ms on the published package (emulator).

**3. Compile code once, eagerly ([P4](docs/PRINCIPLES.md#p4-compile-code-once-eagerly-never-per-call)).** Compile each worklet once per runtime with `prepareJavaScript` and eager compilation, or at build time. Never call `evaluateJavaScript` per worklet, and never rely on the engine's default compile mode.
- *Why:* Hermes keeps about 166 KB alive per lazily compiled module and about 127 KB per `evaluateJavaScript` module, against about 4 KB for prepared, eager code. An app has around 1,500 worklets, so the choice is worth hundreds of MB.
- *Enforced by:* `desktop/many-worklets` and `device/many-worklets`. On the device that's 18.5 KB per worklet for the published package and under 1 KB for `frame-core`.

**4. No raw runtime leaves the core ([P2](docs/PRINCIPLES.md#p2-no-raw-runtime-leaves-the-core)).** Every `jsi::Runtime&` handed out, including the one Reanimated gets from `StableApi.h`, guarantees that no two threads are inside the runtime at once.
- *Why:* Reanimated calls the UI runtime from the main thread for every native event, while a synchronous call can be running on the JS thread. Two threads inside one Hermes runtime corrupt its GC state and crash the app, typically on launch. The upstream suites and TSan don't catch this.
- *Enforced by:* the `runtime-ownership` spec, the `desktop/native-access-during-sync` concurrency detector, and `device/events-during-sync`.

**5. References point one way ([P3](docs/PRINCIPLES.md#p3-references-point-one-way)).** JS → native edges may be strong. Native → JS edges are weak unless exactly one owner outside JS holds them.
- *Why:* if a shared value's native object and its host JS object own each other through native roots, GC can't see the cycle. Every shared value, and everything it references, then lives forever.
- *Enforced by:* `desktop/long-session-retention` and the late slope of `device/mount-churn`: native growth per cycle after cycle 10 is 213 KB on the published package and 15.4 KB on `frame-core`.

**6. Make state machines explicit, specified and checked ([P1](docs/PRINCIPLES.md#p1-state-machines-are-explicit-specified-and-checked)).** Each protocol (runtime lifecycle, ownership, release queue, async calls, shared-value hosts, run loop) keeps its state in one `enum`, changes it through one transition function, and is modelled in TLA+ before it's coded.
- *Why:* lifecycle state spread over independent flags lets a `schedule()` that passed its check race a `teardown()`, starting a thread nobody will stop and leaking the runtime. These are interleavings of individually correct steps, not data races, so TSan and the suites miss them. TLC finds them in seconds.
- *Enforced by:* the 7 TLA+ models in [`specs/`](specs/README.md), checked by `specs/check.sh`, and a transition-table test for each C++ machine.

## What we'd like to discuss upstream

These are listed from cheapest to adopt to most ambitious. Each one stands on its own.

1. **Regression gates for failures the suites can't see.** The upstream suites check one behaviour at a time in a quiet app. Real apps deliver native events while another thread is inside a synchronous call, ship around 1,500 worklets, and re-send the same captured worklet graph on every render. [`docs/GATES.md`](docs/GATES.md) has 15 implementation-agnostic gates (7 desktop, 8 device), one per failure class. The original gates were each checked against a deliberately broken implementation that reintroduces its bug.
2. **The design principles**, above and in [`docs/PRINCIPLES.md`](docs/PRINCIPLES.md), each with the failure it prevents and the check that enforces it.
3. **Model-checked concurrency protocols.** [`specs/`](specs/README.md) has 7 TLA+ models: runtime lifecycle, runtime ownership, release queue, async calls, shareable hosts and the UI run loop. TLC checks them in seconds, with coverage enforced so no invariant holds vacuously.
4. **Targeted changes.** Five of the principles above (native serialization, materialize once, compile once, guarded runtime, one-way references) are local changes that can be adopted one at a time. Details are in [`candidates/frame-core/NOTES.md`](candidates/frame-core/NOTES.md).
5. **The full implementation**, [`frame-core`](candidates/frame-core/README.md): a C++20 core built on these principles, with every state machine mirroring its spec 1:1.

## Results

All comparisons are against the published `react-native-worklets@0.14.0` with `react-native-reanimated@4.8.0` on React Native 0.88.1. Benchmarks and gates use Release builds and the protocol in [`docs/PROTOCOL.md`](docs/PROTOCOL.md): the first launch after a build is discarded and numbers are medians over several launches. Raw records are in [`candidates/frame-core/results/`](candidates/frame-core/results/).

### Compatibility: exact baseline match

Unmodified Reanimated 4.8.0 compiles, links and runs on `frame-core` on both platforms. The upstream runtime suites (tag `4.8.0`, Debug builds as in [`compat/BASELINE.md`](compat/BASELINE.md)) give the same counts as the published package:

| | Worklets suite (passed / failed / skipped) | Reanimated suite |
| --- | --- | --- |
| iOS simulator | 897 / 0 / 14 | 320 / 0 / 0 |
| Android emulator | 901 / 0 / 10 | 320 / 0 / 0 |

### Speed on a physical Android device (TCL T705M, Android 15, arm64)

All 16 latency workloads are faster than the published package measured on the same phone, with no overlapping distributions and nothing slower. Some examples (median µs per operation):

| Workload | Published 0.14.0 | `frame-core` | |
| --- | ---: | ---: | ---: |
| `runOnRuntimeSync`, no-op | 40.7 | 3.3 | 12.3× |
| `runOnRuntimeSync`, mixed payload (fresh) | 3,050 | 681 | 4.5× |
| `runOnRuntimeSync`, 256-key object (fresh) | 2,094 | 530 | 4.0× |
| `runOnRuntimeAsync`, no-op | 713 | 105 | 6.8× |
| `runOnRuntimeAsync`, mixed payload (fresh) | 8,684 | 2,869 | 3.0× |
| 100,000 shared-value writes | 383 ms | 42 ms | 9.0× |

### Memory and mount cost (device gates, Android emulator)

| Gate | Published 0.14.0 | `frame-core` |
| --- | ---: | ---: |
| `many-worklets`: memory per distinct worklet (PSS) | 18.5 KB | < 1 KB (measured −0.93) |
| `mount-churn`: median mount, 200 animated rows | 337 ms | 50.5 ms |
| `mount-churn`: native growth per cycle, cycles 10–30 | 213 KB | 15.4 KB |
| `live-data`: JS-thread CPU, 20 views fed live arrays | 1,070 ms | 85 ms |

`events-during-sync` (native events during synchronous calls) passes with no crashes and no inconsistent reads. On the TCL phone the same four gates pass, with 118 fps on its 120 Hz display in `live-data`.

### Desktop

All 7 desktop gates pass on real Hermes runtimes and threads (`host-jsi`), including the concurrency detector, which fails on the first moment two threads are inside one runtime. The desktop gates compare against the harness's own simple reference core, not against upstream, so they show correctness under stress, not speed. Records: `gates-desktop-{frame-core,reference}.jsonl`.

Under ThreadSanitizer the desktop gates pass with 0 reports, and the desktop workloads and scenarios are clean under both ThreadSanitizer and AddressSanitizer + UBSan.

### What isn't proven yet

- **Bundle Mode** is out of scope; the baseline skips its tests too.
- **Four newer device gates** (`code-cache-after-gc`, `external-memory-pressure`, `large-data-tick-churn`, `warm-cache-and-roundtrip`) haven't been recorded for `frame-core` yet.
- **Physical-device numbers come from one Android phone.** iOS was measured on the simulator only: the suites, plus a Debug benchmark smoke run.
- **Emulator CPU and timing vary up to 3× between launches,** so the emulator gate numbers above are medians and the CPU rules are deliberately wide. The physical device decides.
- **One async case doesn't improve on the emulator:** `async/noop` is within noise (+3.7%). On the physical device it is 6.8× faster.

## Why a clean-room rewrite?

Upstream is MIT-licensed, so this wasn't a legal requirement. It was a methodological one. We wanted to know whether the **public interface alone** (the JS exports, the Babel plugin's output, the runtime globals and `StableApi.h`) is enough to build a compatible Worklets. It is. We also wanted a design that started from the failure modes rather than from the existing code. So no upstream implementation was read or copied. The interface was taken from the published types and observed black-box, and upstream's tests are used, with attribution, as the compatibility oracle. `npm run check:clean-room` enforces this mechanically.

That also makes the comparison fair. Both implementations run the same suites, gates and benchmarks under the same harness.

## What's in the repository

| | |
| --- | --- |
| [`candidates/frame-core`](candidates/frame-core/README.md) | The C++20 implementation: state machines that mirror the specs, a guarded runtime, a flat immutable `Frame` codec, `StableApi.h` 0.12.1, and C++ unit tests. |
| [`packages/worklets-babel-plugin`](packages/worklets-babel-plugin/) | A clean-room Worklets Babel plugin. It matches the published plugin's output on 581/581 files, as written and after React Compiler or CommonJS transforms. |
| [`docs/INTERFACE.md`](docs/INTERFACE.md), [`packages/worklets-api`](packages/worklets-api/) | Everything a drop-in Worklets 0.14 must provide (92 JS exports, plugin output, runtime globals, `StableApi.h`, build integration), with an API surface check. |
| [`docs/GATES.md`](docs/GATES.md), [`compat/gates.json`](compat/gates.json) | The regression gates, their thresholds and validation. |
| [`specs/`](specs/README.md) | TLA+ models of the concurrency protocols, checked by `specs/check.sh`. |
| [`host-jsi/`](host-jsi/README.md) | A desktop harness: C++ cores on real Hermes runtimes and threads, with sanitizer presets and a concurrency detector. It iterates in seconds, with no simulator. |
| [`device/`](device/README.md) | A React Native 0.88.1 app that runs the upstream suites, the device gates and the benchmarks on iOS and Android. One script switches implementations. |
| [`candidates/cpp-skeleton`](candidates/cpp-skeleton/README.md) | A starting point for another implementation. It builds and links with Reanimated, and every API is a stub. |
| [`docs/DESIGN.md`](docs/DESIGN.md) | The bug families behind recurring Reanimated/Worklets issues, and a broader re-architecture proposal (including parts that belong in Reanimated). |

## Reproduce it

```bash
npm install && npm run submodules
npm test            # clean-room check, Node conformance, API surface, package checks
specs/check.sh      # model-check all TLA+ specs (needs a JDK)
```

Desktop gates, comparing the reference core with `frame-core` (needs CMake ≥ 3.22, Ninja, and the Hermes build from the device app's Pods):

```bash
(cd host-jsi && cmake --preset release && cmake --build --preset release)
cmake -S host-jsi -B host-jsi/build/frame-core -G Ninja -DCMAKE_BUILD_TYPE=Release -DBENCH_CORE=$PWD/candidates/frame-core/host
cmake --build host-jsi/build/frame-core
node host-jsi/scripts/run.mjs --gates --launches 2 --out results/gates-desktop-reference.jsonl
node host-jsi/scripts/run.mjs --gates --build-dir host-jsi/build/frame-core --launches 2 --out results/gates-desktop-frame-core.jsonl
node scripts/gates-compare.mjs --candidate results/gates-desktop-frame-core.jsonl --baseline results/gates-desktop-reference.jsonl
```

For the upstream suites, device gates and benchmarks, see [`device/README.md`](device/README.md). Requirements: Node 24+, Xcode and CocoaPods, the Android SDK, CMake 3.22+ and Ninja.

## Contributing

Read [`AGENTS.md`](AGENTS.md) first. It has the rules (clean room; compatibility before numbers; no claims beyond the data), the full development loop, and the known traps. New ideas go in their own `candidates/<name>/` with a `NOTES.md` that states the hypothesis before the code.

## Acknowledgements

[Reanimated and Worklets](https://github.com/software-mansion/react-native-reanimated) are by Software Mansion. This project depends on their published packages as the baseline, and on their test suites, used with attribution, as the definition of compatible behaviour.
