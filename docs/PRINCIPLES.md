# Architectural principles for a rewrite

Constraints any design must meet. Each one says what to do, which failure it prevents, and the check that enforces it. They don't replace `docs/REWRITE-HANDOFF.md` §4 (the proposed design); they are the rules that design must follow.

The failures are real. Passing the upstream suites and TSan does not rule any of them out: the suites test behaviour one test at a time on a quiet app, and TSan can't see logic races or engine-internal corruption. `docs/GATES.md` has a gate for each.

## P1. State machines are explicit, specified and checked

**Rule.** Every component whose behaviour depends on history is one explicit state machine:

- runtime lifecycle,
- runtime ownership and reentry,
- release and wake queues,
- async calls,
- shared-value hosts,
- run loop and frames,
- synchronizable locks.

Concretely:

- **One `enum class` holds the state,** and every other predicate is derived from it. No independent flags.
- **One transition function changes it,** under one lock, and asserts the transition is legal in debug builds.
- **Check-then-act is a single transition.** Unreachable states fail loudly.

**Why.** State spread over independent flags (`alive`, `aborted`, `teardownRequested`, `stop`, `threadStarted`, a nulled pointer…) gives different code paths different answers to "is it alive?". It also opens windows between a check and the action that depends on it.

A typical result: `schedule()` passes its check; `teardown()` destroys a worker that has no thread yet; the late job starts a thread nobody will ever stop. That's a leaked thread and a leaked runtime. Bugs like this are interleavings of individually correct steps, not data races, so TSan and the suites miss them. A model checker finds them in seconds.

**Enforced by:**
- a TLA+ spec per protocol in `specs/`, written and checked (`specs/check.sh`) before its C++;
- a transition-table test per machine;
- a desktop interleaving test under TSan.

`specs/README.md` lists the required specs and their invariants; `specs/runtime-lifecycle/Lifecycle.tla` is the template.

## P2. No raw runtime leaves the core

**Rule.** Every `jsi::Runtime&` the core hands out, including the one `StableApi.h`'s `getJSIRuntimeFromWorkletRuntime` returns to Reanimated, is one through which no two threads can be inside the runtime at once. The core owns that guarantee; callers can't break it.

Which mechanism provides it is a design decision to settle by experiment:
- a guarding decorator: owner-thread fast path, a token for other threads;
- or never borrowing a runtime across threads: synchronous calls hop to the owner thread and wait.

Measure both on `sync/noop` and the gates.

**Why.** Reanimated calls the UI runtime directly through the runtime reference it gets:
- from the main thread, for every native event (`NativeProxy::handleEvent`);
- from the JS thread, during setup.

If synchronous calls (`runOnUISync`, `runOnRuntimeSync`) can run on the caller's thread while Reanimated is inside the same runtime, two threads end up in one Hermes runtime. That corrupts its GC state and crashes the app, typically on launch.

**Enforced by:**
- the spec `runtime-ownership`;
- the gates `desktop/native-access-during-sync` (the host detects any overlap) and `device/events-during-sync`.

## P3. References point one way

**Rule.** Edges from JS to native may be strong. Edges from native to JS are weak, unless exactly one owner outside JS holds them. Native state (brands, host objects) must never own the object that owns it.

Make this a type rule: a strong JS handle type that only the owning component can create, and brands that hold weak or resolver references. When a cycle seems necessary, break it on the brand side. For example, the brand on a shared value's host object holds the native value weakly, plus enough to rebuild it around the same object if host code sends that object again later.

**Why.** Suppose a shared value's native object holds its host JS object through a strong handle, and the host object's native state holds the native object back. GC can't see through native roots, so neither is ever freed. Every shared value an app creates, and everything it references, lives forever, growing with every mounted component.

**Enforced by:**
- a retention check per value kind (worklet, shareable, synchronizable, remote function, retained serializable);
- the gates `desktop/long-session-retention` and `device/mount-churn` (late slope);
- the diagnostic `device/mount-churn-curve`, which records each runtime's live heap.

## P4. Compile code once, eagerly, never per call

**Rule.** Prefer compiling worklet code at build time: one bytecode module per app, from the Babel plugin. Otherwise compile once per runtime with `prepareJavaScript` + `evaluatePreparedJavaScript` and eager compilation. Never use `evaluateJavaScript` per worklet, and never rely on the engine's default compile mode.

**Why.** Measured on Hermes with one small module per worklet:

| How a module is compiled | Memory kept per module |
|---|---|
| Lazy compilation (the default in a typical Android Hermes release build) | about 166 KB |
| `evaluateJavaScript`, any mode | about 127 KB |
| Prepared JavaScript, eager | about 4 KB |

An app has on the order of 1,500 worklets, so the choice is worth hundreds of MB.

**Enforced by:** the gates `desktop/many-worklets` (the host makes the default lazy on purpose) and `device/many-worklets`.

## P5. Materialize a value once per runtime

**Rule.** A worklet, or any value the target runtime already has, is built there once and reused, held weakly and keyed by identity. Re-sending a closure that captures a graph the target already has costs only the new parts.

**Why.** Reanimated creates a new style closure on every render, and each one captures the same deep graph of helper worklets (10–14 levels). Rebuilding that graph on every send costs about 1 s of UI-thread decoding when a screen with many animated components mounts. Users feel that as hundreds of milliseconds of tap latency.

**Enforced by:**
- `desktop/resend-shared-graph`, which counts bytes the **target** allocates per re-send (deterministic, unlike timing);
- `device/mount-churn`.

## P6. One native representation per crossing

**Rule.** As in `docs/REWRITE-HANDOFF.md` §4.2:
- one immutable encoded frame per crossing, built by one native walk over the source;
- no parallel object trees;
- no serialization logic in JS.

**Why.**
- Two representations of each value (for example a native tree plus a copy in another language's storage) cost both time and memory.
- Walking values in JavaScript costs JS-thread time on every write. With live data flowing into many animated views, native serialization saves about a third of the JS thread's CPU.

**Enforced by:** `device/live-data` and the `host-jsi` workloads.

## P7. Test the integration surface the way Reanimated uses it

**Rule.** Before the JS API is polished, test the paths where Reanimated meets the core: raw runtime access from native code, shared values hosted on the UI runtime, mappers capturing helper graphs, and events during synchronous calls. Use real usage patterns, at real scale.

**Why.** The failures that matter most in apps (crashes, memory blow-ups, leaks, slow mounts) sit on that surface. The upstream suites exercise it one test at a time on a quiet app.

**Enforced by:** the device gates. Before calling a candidate done, also run it inside a real app.

## P8. Never hold a lock while calling into JSI

**Rule.** Copy what you need under the lock, release it, then call into the runtime. Rank locks, and assert the ranking in debug builds. This is `docs/REWRITE-HANDOFF.md` §4.1, repeated here because P1's single lock per machine makes it easy to break.

**Enforced by:** TSan presets in `host-jsi`, the `runtime-ownership` spec, and the debug deadlock detector.

## P9. Measure what matters, from outside

**Rule.**
- Judge by gates and device numbers, not microbenchmarks alone.
- Count allocations and memory, not just time.
- When timing is ambiguous, read the engine's own counters (`HermesInternal.getInstrumentedStats()`).
- Know where the time actually goes before optimizing. During continuous chart animation, Worklets code is a fraction of a percent of the main thread, and drawing (Skia, the GPU driver) is most of it. A faster runtime only shows where serialization and cross-runtime calls dominate: mounting, live data and sync calls.

**Enforced by:** `docs/GATES.md`, `docs/PROTOCOL.md`, `scripts/gates-compare.mjs`.

## P10. Language is secondary

**Rule.** Stay in C++ at the JSI boundary unless a self-contained piece clearly benefits from Rust (its main draw would be `loom` for model-checking queues against real code).

**Why.**
- The worst failures here are design failures that compile fine in any language: unguarded runtime access at the C++ boundary with Reanimated, ownership cycles (Rust's `Arc` doesn't prevent them), and logic races.
- Plain data races are the part a language would prevent, and TSan already catches those.
- An FFI layer between JSI and another language adds a boundary on the hottest path.

P1's specs catch more of these failures than a language change would.
