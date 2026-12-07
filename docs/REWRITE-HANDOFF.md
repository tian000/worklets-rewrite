# Rewrite handoff: a clean-room C++ Worklets

This page is for whoever writes a candidate. Everything around the rewrite is built: interface spec, Babel plugin, test harnesses at three levels, baselines, regression gates, a spec checker, and a C++ skeleton that already builds and links with Reanimated. This page is the architecture brief: what to build, in what order, which ideas to try, and how you'll know it worked.

Read in this order: `AGENTS.md` (rules, commands, traps), **`docs/PRINCIPLES.md` (the constraints any design must meet)**, this page, then `specs/README.md` and `docs/GATES.md`.

**This is a from-scratch rewrite.** Start your candidate from `candidates/cpp-skeleton/` (copy it to `candidates/<your-name>/`).

## 1. The job

Build `candidates/<name>/`, a package named `react-native-worklets`, such that:

1. **Published, unmodified Reanimated 4.8.0 runs on it** on iOS and Android.
2. **The upstream suites pass at the baseline counts** (`compat/BASELINE.md`): iOS Worklets 897 / Reanimated 320, Android 901 / 320, zero failures.
3. **It beats the baseline on device benchmarks** (`docs/DEVICE-BASELINE.md`, Release, protocol in `docs/PROTOCOL.md`), and removes the bug families in scope (section 3) without regressing others.
4. **It passes the regression gates** (`docs/GATES.md`): desktop gates against the reference core, device gates against the published package, judged by `scripts/gates-compare.mjs`.
5. **Its protocols are specified and checked** (`specs/README.md`): one TLA+ spec per concurrent protocol, `specs/check.sh` green, and the C++ mirrors each spec as an explicit state machine (`docs/PRINCIPLES.md` P1).

Order of proof: compatibility first, then performance. A faster candidate that fails suites doesn't count.

## 2. Fixed constraints

- **Clean room.** No upstream implementation code, and don't read upstream runtime or plugin source to write yours. Interface, docs, tests and black-box observation are fine (`AGENTS.md` rule 1).
- **Public JS API is fixed:** the 92 exports in `packages/worklets-api/surface.json`, with upstream's observable behaviour as the suites check it.
- **The C++ API Reanimated compiles against is fixed:** `StableApi.h` version `0.12.1` (`docs/INTERFACE.md` section 4): `Serializable` with its `ValueType` enum, holders, `scheduleOnUI`, `isOnUIThread`, `extractSerializable`, `runSyncOnRuntime` overloads, `installRequestAnimationFrame`, `JSIValueToStdString`.
- **Build integration is fixed:** pod `RNWorklets`; Gradle `:react-native-worklets` publishing prefab `react-native-worklets::worklets` / `libworklets.so`; version `0.14.x` or a prerelease.
- **Runtime globals that external code reads** (`docs/INTERFACE.md` section 3): `__RUNTIME_KIND`, `_WORKLET`, `_getAnimationTimestamp`, `__frameTimestamp`, `requestAnimationFrame` + finalizer, timers and microtasks on the UI runtime, `console`, `performance.now`.
- **What you control that upstream doesn't let others change:** the **Babel plugin** (`packages/worklets-babel-plugin`) compiles the app *and* Reanimated's JS, so the plugin↔runtime format is yours to change as long as your plugin and your runtime agree and Reanimated's JS still works. Unknown: which worklet properties Reanimated's own JS reads besides `__workletHash` (via `isWorkletFunction`). Find out black-box before changing the format (e.g. rename a property in a branch and run the Reanimated suites), not by reading Reanimated's source.

## 3. What's in scope from the design doc

`docs/DESIGN.md` diagnoses six bug families across Reanimated + Worklets. A Worklets drop-in under unmodified Reanimated can fix some of them:

| Family (DESIGN.md) | In scope for this rewrite? | Where it lives |
| --- | --- | --- |
| 1. Cross-runtime references with no owner → leaks, long-session GC slowdown | **Yes** (§5.1) | Serialization cache, remote-function registry, handle lifetime |
| 2. Closures deep-copied at runtime in JS → serialization ANRs | **Yes** (§5.2) | Capture/serialization path, shared values |
| 3. Locks held across runtime calls → deadlocks/ANRs | **Yes, for Worklets' own locks** (§5.3) | Runtime threads, queues, synchronizables |
| 4. Two writers to the view tree | No: Reanimated's (§5.4) | |
| 5. Forgeable protocol, fatal cross-runtime errors | **Partly** (§5.5): unforgeable handles, version check at runtime init, atomic runtime init. Error *semantics* must still match the suites. | Handle branding, runtime init, error transfer |
| 6. RN-internals coupling | Mostly Reanimated's; keep Worklets' own RN surface small (§5.6) | |
| 5.7 declarative engine, 5.8 gesture bindings | No: Reanimated / Gesture Handler | |

## 4. Proposed architecture

These are proposals backed by the evidence gathered so far; test the risky ones as experiments first (section 6).

### 4.1 Threads and runtimes: one owner per runtime (fixes family 3)

- Three kinds of runtime: the RN runtime (owned by React Native), the **UI runtime** on the platform main thread, and **worker runtimes**, each owning one thread and one FIFO queue (`createWorkletRuntime`).
- A runtime's JS state is touched only by its own thread. Other threads post jobs. Queues: MPSC, FIFO per runtime, cancellation for `abortWorkletRuntime`.
- **Rule: never hold a lock while calling into JSI.** Copy out under the lock, release, then touch the runtime. Enforce it: a ranked-lock wrapper that asserts in debug, plus TSan runs in `host-jsi` (they work; see `host-jsi/README.md`).
- Sync calls (`runOnUISync`, `runOnRuntimeSync`) are post-and-wait, except when already on the target thread (run inline; the suites cover nested sync calls). Add a debug deadlock detector (waiting on a runtime that is waiting on you fails fast).
- The UI runtime's run loop owns: jobs, microtasks (drained after each job), timers (`setTimeout`/`setImmediate`/`setInterval`), and frames (`requestAnimationFrame` + finalizers, `__frameTimestamp`). Reanimated supplies the frame source through `installRequestAnimationFrame`. The `run loop` suite (~84 tests) defines the ordering rules; read its tests as the spec.

### 4.2 One value representation, one owner

Keeping two representations of every value (say, a C++ object tree plus a copy in other storage) costs both time and memory. Have exactly one:

- **An immutable, ref-counted "frame" per crossing**: a value graph encoded into one contiguous buffer (nodes, edges, string bytes, binary payloads), built by **one native graph walk over JSI from the source runtime**, not by JS calling native once per node. Strings and keys are copied once; repeated keys are interned per frame.
- Decoding builds the JS value directly in the target runtime from the frame. Cache decoded property names per frame for repeated reads.
- Special kinds stay out-of-line as handles inside the frame: functions (remote-function handles), worklets (code hash + captures frame), host objects / native state, shareables, synchronizables, array buffers (copy vs share is a semantic question the `memory` suite answers).
- **`Serializable` for `StableApi.h`** becomes a thin view over a frame (or a frame node), created only when Reanimated asks (`extractSerializable`), not a parallel tree.
- Measure the small-capture case first. A frame for one number must not cost more than today's per-call overhead (sync no-op ≈ 9–11 µs on device); consider inline encoding for primitives and tiny captures.

### 4.3 Captures and code (fixes family 2)

- Code is registered **once per runtime by hash** (the plugin already emits stable hashes); calls send hash + captures frame + arguments frame.
- **Build-time capture layout:** extend our plugin to emit, per worklet, the kind of each captured variable (constant, shared value, worklet, function, plain data). Constants can be folded into code; shared values become handles; only plain data needs a frame. Fall back to the generic walk for unknown kinds.
- **Shared values and synchronizables:** primitives in atomic cells (no serialization on write); objects as versioned immutable snapshots swapped atomically; readers cache the materialized JS value per snapshot version. The suites' `memory` tests define what must be observable.

### 4.4 Ownership and caching (fixes family 1)

Today's evidence: the serialization cache is ~95% of the app's Hermes WeakMap entries in long sessions, and "reused" inputs are ~2× faster than fresh because of it (`docs/DEVICE-BASELINE.md`). Keep the speed, lose the retention:

- **Every cross-runtime handle has an owner** (a generation-checked handle table). Owners: a call (released when it settles), a runtime (released on destroy), or a JS object on the RN side (released by finalization: NativeState/HostObject destructors or `FinalizationRegistry`).
- **Remote functions** (RN functions called from worklets): the RN-side function is retained only while some worklet-side holder exists; holders release on destruction (a message to the RN runtime), not never.
- **The serialization cache:** don't key a WeakMap by every serialized object. Candidates to evaluate: attach the frame to the source object as native state (no WeakMap growth; check identity and mutation semantics against the `memory` suite and `setSerializableMapping`/`getSerializableMapping`); or bound the cache by size/age. Watch the long-session effect with the `closure-churn-retention` scenario and a GC-time measurement.
- **`createShareable` / `createSynchronizable` / custom serializables** keep their documented lifetimes; the suites check them.

### 4.5 Protocol, init and errors (family 5, partly)

- Brand handles with native state (unforgeable from JS) instead of a writable `__serializableRef`-style property.
- At runtime creation, check that the JS side and native side agree on a protocol version; install all globals before the first job runs.
- Errors keep name, message and stack across runtimes; the exact behaviour (what crashes, what reports, what rethrows) is defined by the `runtimes` suite's error tests and must match. Don't change error semantics for "containment" unless the suites still pass.

### 4.6 State machines (P1)

Every protocol in 4.1–4.5 is a state machine:
- runtime lifecycle, and ownership and reentry (4.1);
- the release queue and the handle lifetime (4.4);
- async calls, shareable hosts and synchronizables (4.3, 4.4);
- the run loop (4.1).

Design each one as a spec first (`specs/README.md` lists them, with their invariants), check it with TLC, then implement it:
- one `enum class` state per machine;
- one transition function under one lock that asserts legal transitions;
- derived predicates instead of flags;
- check-then-act as a single transition.

`specs/runtime-lifecycle/Lifecycle.tla` is the template: a worker lifecycle as one explicit machine, with safety, legal-transition and liveness checks.

### 4.7 What not to do

- Don't port upstream's design to C++ object-for-object; the bugs are design bugs.
- Don't keep two representations of a value at any point.
- Don't make Bundle Mode work now (out of scope; Bundle-Mode-only tests are skipped by the baseline too).
- Don't add features Reanimated doesn't use before the suites pass.
- Don't encode state in independent flags (P1); don't hand out a raw `jsi::Runtime&` (P2); don't let native state own the JS object that owns it (P3); don't `evaluateJavaScript` per worklet or trust the engine's default compile mode (P4); don't rebuild what a runtime already has (P5).

## 5. Build-up order and gates

Each step ends with a measurable gate. Use `run-suites.mjs --only "<suite>"` to run one suite group.

| Step | Build | Gate |
| --- | --- | --- |
| 0 | Specs for runtime lifecycle, ownership, release queue and async call (`specs/README.md`); the state `enum`s and transition functions they imply, with transition-table tests | `specs/check.sh` green; transition-table tests green |
| 1 | JS-only utilities (`isBundleModeEnabled`, `getRuntimeKind`, `isWorkletFunction`, feature flags) and a TurboModule install path that creates the UI runtime and installs globals | The ReJest runner starts and reports (today the skeleton dies on `isBundleModeEnabled`) |
| 2 | Worker runtimes + queues + `runOnRuntime*`/`scheduleOnRuntime*` with primitive values only; `host-jsi` contract v2 adapter (`uiRuntime`, `makeWorklet`, `runNative`, host-created runtimes) | `host-jsi` driver runs noop/tiny-capture; TSan clean; desktop gate `native-access-during-sync` passes |
| 3 | Frames: full value transfer, worklets with captures, remote functions, errors | `runtimes` suite green on both platforms; `host-jsi` workloads + scenarios clean under ASan and TSan; desktop gates `many-worklets`, `resend-shared-graph`, `long-session-retention` pass |
| 4 | UI runtime run loop: microtasks, timers, rAF, finalizers | `run loop` suite green |
| 5 | Memory model: serializables, mappings, custom serializables, shareables, synchronizables, ownership/release; specs `shareable-host` (and synchronizables) first | `memory` suite green (incl. Nitro hybrid objects), `babel plugin` suite green, `reload` suite green; a retention check per value kind (P3) |
| 6 | `StableApi.h` for real: holders, `scheduleOnUI`, `runSyncOnRuntime`, `extractSerializable`, `installRequestAnimationFrame`; the runtime handed to Reanimated is guarded (P2) | Reanimated suites 320/320 on both platforms; all four device gates pass (`device/README.md` "Device gates") |
| 7 | Performance work: capture layouts, caching strategy, small-capture fast path, build-time worklet bytecode (P4) | Release device benchmarks vs baseline per `docs/PROTOCOL.md` (discard launch 1, ≥3 alternating launches, >15% to call it on simulators); gates still pass; then physical devices and a real app |

Keep `npm test` (clean-room, surface check) and `specs/check.sh` green at every commit.

## 6. Experiments worth running before committing to a design

Cheap at levels 1–2; record each as a candidate with `NOTES.md` (hypothesis first).

| Question | Where | Signal |
| --- | --- | --- |
| Frame encoding vs per-node objects for capture/decode cost and allocations, including the one-number case | `native/cpp-host-template`, then `host-jsi` | allocs/op, µs/op for tiny-capture and mixed payload |
| One native graph walk vs JS-driven walk | `host-jsi` (implement both in a core) | `arguments-roundtrip` and `wide-object` µs/op |
| Cache strategies: none / identity WeakMap / native-state-on-source / bounded | `host-jsi` + a long-session scenario (add one: many screens' worth of fresh closures, measure GC time and heap) | reused vs fresh speed, retained handles, GC time |
| Capture layout from the plugin | plugin + `host-jsi` | closure-roundtrip µs/op, allocations |
| Atomic shared numbers vs messages; snapshot objects | `host-jsi` `shared-write-storm`, plus an object-read workload (add it) | ns/write, stale reads (must be 0) |
| Where sync calls run (P2): borrow the target runtime on the caller's thread behind a guard, vs hop to the owner thread and wait | `host-jsi` (`sync/noop`, payload workloads, gate `native-access-during-sync`), spec `runtime-ownership` | µs/op, zero overlaps, no deadlock in the spec |
| Worklet code compiled at build time (one bytecode module from the plugin) vs prepared + eager per runtime (P4) | plugin + `host-jsi` gate `many-worklets`, first-call latency on the UI runtime | KB per worklet, first-call µs |

## 7. Known unknowns

- Which worklet properties Reanimated's JS relies on (affects how freely the plugin format can change). Find out black-box.
- Exact semantics the suites encode for: array-buffer sharing vs copying, mapping cache identity, error propagation in sync vs async calls, reload behaviour. Read the tests (they're the spec); don't read the implementation.
- Device noise: simulators/emulators can't resolve differences under ~15%; plan for physical devices before a go/no-go.
- Hermes is prebuilt and uninstrumented in `host-jsi`: TSan/ASan cover your code and your JSI use, not the engine.

## 8. Unblock yourself

When something blocks you, use the matching recipe below. When a choice is ambiguous:
- decide by `docs/PRINCIPLES.md`, the specs and the suites (the tests are the spec);
- write the decision and the alternative you rejected in your candidate's `NOTES.md`;
- continue.

| Blocker | Do this |
| --- | --- |
| A binary is killed (exit 137, "Killed: 9") | Likely binary allowlisting (e.g. Santa). Confirm with `santactl fileinfo <path>` and take the SHA-256. Ask the user to approve that **exact SHA** through their organization's process, then `santactl sync` and re-check `fileinfo`. Never approve another binary; never work around the allowlist. |
| A jar or tool to run (TLC, Apalache) | Jars run on the installed JDK (`java` 17 / 23): no native binary, so nothing for an allowlist to block. `specs/check.sh` downloads TLC itself. |
| `host-jsi` can't find Hermes in a worktree | Pass `-DHERMES_DESTROOT=<checkout with device/app/ios/Pods>/device/app/ios/Pods/hermes-engine/destroot`, or run `pod install` there (`LANG=en_US.UTF-8`). |
| `device/app` has no `node_modules` | `cd device/app && npm install`. iOS also needs `pod install`. |
| No emulator or simulator running | Android: `$HOME/Library/Android/sdk/emulator/emulator -avd bench-api35 -no-snapshot-save &`, then `adb wait-for-device`. iOS: `xcrun simctl list devices`, then `xcrun simctl boot <UDID>`. |
| A driver dies with `EADDRINUSE` on 8082, or receives another app's hello | The suite, bench and gate drivers all use port 8082, and `adb reverse` forwards an emulator's app to it. Run **one device driver at a time**: never iOS and Android drivers concurrently, and never two sessions at once. |
| Suites fail right after changing the plugin or implementation | Restart Metro with `--reset-cache`, and load the bundle once before the run (the reload suite can crash React Native on a cold Metro). |
| An iOS link error on `Sealable` | The Debug/Release prebuilt-flavor trap in `AGENTS.md`: delete the listed Pods and facades, `pod install`, rebuild. |
| A flaky upstream test | Re-run once. If it passes, record it, with its name and both results, in `NOTES.md`. Known flake: Reanimated `withTiming` "width from pixels to percents" (both API variants). Never add an exclusion to make a candidate pass. |
| You need upstream behaviour the docs don't state | Observe it black-box: run the published package on inputs (`packages/worklets-babel-plugin/README.md`) or read the suite's tests. Never read upstream implementation source. |
| Results to keep | `results/` is gitignored. Put records that back a claim under your candidate (as `compat/gates-validation/` does for the gates) and cite them in `NOTES.md`. |

Commit early and often. Harness or gate fixes go in their own commits, with the reason (`AGENTS.md` rule 2).

## 9. Pointers

| Need | Read |
| --- | --- |
| Rules, commands, traps | `AGENTS.md` |
| Constraints any design must meet | `docs/PRINCIPLES.md` |
| Protocol specs and the template | `specs/README.md`, `specs/runtime-lifecycle/` |
| What "done" means beyond the suites | `docs/GATES.md`, `compat/gates.json`, `compat/gates-validation/` |
| Interface details | `docs/INTERFACE.md`, `packages/worklets-api/` |
| Why and what to fix | `docs/DESIGN.md` §1–5 |
| Measuring | `docs/PROTOCOL.md`, `docs/DEVICE-BASELINE.md`, `compat/BASELINE.md`, `host-jsi/README.md` |
| Skeleton and its build-up notes | `candidates/cpp-skeleton/README.md` |
| Plugin format and how it was observed | `docs/INTERFACE.md` §2, `packages/worklets-babel-plugin/README.md` |
| Running everything on devices | `device/README.md` |
