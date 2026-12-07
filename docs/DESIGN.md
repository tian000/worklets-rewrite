# Worklets re-architecture: designing out recurring Reanimated/Worklets bugs

- **Status:** Draft for discussion
- **Date:** 2026-12-01
- **Scope:** `react-native-worklets` runtime and the Reanimated integration it serves. Language choice (C++ or Rust) is a secondary decision covered in [§8](#8-language-choice).
- **Inputs:** production incident patterns seen in a large React Native app, and the most-discussed upstream issues in `software-mansion/react-native-reanimated`.

---

## 1. Summary

The bugs large production apps keep hitting in Reanimated/Worklets — leaks and GC slowdown, serialization ANRs, deadlocks, crashes on unmounted views, fatal cross-runtime JS errors and upgrade breakage — are not independent defects. They come from six design choices in the current architecture:

| # | Design choice | Bug family it produces |
| --- | --- | --- |
| 1 | Cross-runtime references have no owner | Leaks, long-session GC slowdown |
| 2 | Closures are deep-copied at runtime, in JS | Serialization ANRs, jank on shared-value writes |
| 3 | Locks held while calling into a JS runtime | Deadlocks, ANRs |
| 4 | Two writers to the view tree, addressed by bare tag | Crashes/log floods on unmounted views, flicker, reset values |
| 5 | Stringly-typed, forgeable cross-runtime protocol | Fatal `JSError`s, type confusion |
| 6 | Integration through private React Native internals | Breakage on every RN/Expo upgrade, long-lived patches |

This doc proposes one architectural change per cause. The two highest-leverage changes are **scoped ownership of cross-runtime handles** (fixes 1) and **build-time closure capture** (fixes 2, and removes most of the work that makes 1 expensive). Together with a **single-writer animated-props layer** (fixes 4), they cover every production incident pattern in this survey.

It also makes **declarative transitions the primary engine** (5.7) and adds **native gesture bindings** for common input-to-style mappings (5.8), so most animations run no JS per frame. Worklets remain for gesture logic that needs real code. Alternatives that were considered and rejected or deferred, including Static Hermes compilation and a general node graph, are in [§9](#9-alternatives-considered).

## 2. Goals and non-goals

**Goals**

- Eliminate each bug family by construction, not by patching individual call sites.
- Keep the public Reanimated/Worklets JS API source-compatible where possible; call out every break.
- Make failures local and observable: a broken animation should disable itself and report, not crash the app.
- Reduce the RN-internals surface so Expo/RN upgrades stop being incident sources.

**Non-goals**

- A faster serializer for the current design. Porting the current design to another language or a faster encoder does not remove its bug families (see [§8](#8-language-choice)).
- Replacing Hermes/JSI or React Native's renderer.
- Deciding the upstream contribution strategy. Some pieces could go to Software Mansion as PRs; others may only make sense in a fork.

## 3. Evidence

### 3.1 Production incident patterns

Patterns observed in a large production React Native app (anonymised; dates, versions and metrics omitted):

| What | Cause family |
| --- | --- |
| Android ANRs; diagnosis: assigning a shared value's `.value` serializes the functions it carries, so teams stubbed `withTiming`/`useSharedValue` on low-end devices | 2 |
| Reanimated upgrade taken for a memory leak believed to contribute to ANRs | 1 |
| Android crash-rate regression in `reanimated.nativeProxy.EventHandler.receiveEvent` (upstream #9524) | 5 |
| iOS fatal `JSError` (`Value is null, expected an Object at _maybeFlushUIUpdatesQueue`) at the Reanimated UI-updates flush | 5 |
| Android image-loading crash: an event fired inside Glide's callback, Reanimated flushed the view tree mid-callback and Glide threw. Fixed by posting the event (same fix as `expo/expo#40212`) | 4 |
| Long-session slowdown: Hermes young-gen GC walks every WeakMap entry; ~95% of entries came from the Worklets serialization cache, which also pinned closed screens' render scopes. App stays 2–3× slower until restart | 1, 2 |
| Code review found `__serializableRef` can be set from JS, letting a foreign native object be passed as a serializable (`SerializableJSRef` type confusion) | 5 |
| After Expo SDK 57: `synchronouslyUpdateUIProps failed for tag N` with a full stack trace on almost every frame on Android (1M+ log lines, an ANR with the UI thread stuck building stack traces). Upstream #10280; fixed by bumping to Reanimated 4.7.2 / Worklets 0.13.1 | 4, 6 |
| FlashList recycling freezes a component instance; Reanimated then writes `ref.current` on the frozen object and crashes | 4 |
| Apps maintain patches on Reanimated and Worklets across upgrades; Reanimated 4.8 requires RN 0.87 | 6 |

### 3.2 Upstream issue patterns

Most-discussed upstream issues, grouped the same way:

- **Leaks (1):** #9661 (the `__remoteFunctionRegistry` never releases JS functions captured by worklets), #5800 (`useSharedValue`), #3304 and #2824 (array values), #5280 (unmounting animated components).
- **Serialization (2, 5):** #4613 (`runOnJS` "Object is not a function"), #5442/#5443 ("Attempted to extract from a HostObject that wasn't converted to a Shareable"), #5445 ("valueUnpacker not found").
- **Locks and threads (3):** #11121 (open: Android deadlock — `getSettledUpdates` builds JSI values while holding the animated-props registry lock, forming a three-thread cycle with Hermes' lock), #3062 (semaphore ANR), #2251/#5884 (ANR in `performOperations`), #8564/#8579 (ANR in `ReanimatedCommitHook::maybeInitializeLayoutAnimations`), #6245 and #4978 (races between JS and UI threads).
- **View tree (4):** #8422 (118 comments; `NullPointerException` in `dispatchGetDisplayList` with `exiting` animations), #7493 (199 comments; occasional Android crash on entering animations), #7666 (`EXC_BAD_ACCESS` in `ShadowNode::clone`), #9635 (shared value reset by a Fabric re-commit), #10280, and the flicker cluster #5671, #6992, #6865, #6093.
- **Upgrades (6):** #8235 (crash on first start with the New Architecture check), #4783 and #3884 (crashes on reload/restart), #10499 (4.3.0 regression from `FORCE_REACT_RENDER_FOR_SETTLED_ANIMATIONS`).

## 4. Current architecture, briefly

1. The Babel plugin turns each `'worklet'` function into code plus a closure object.
2. At call time (`runOnUI`, `runOnRuntime`, shared-value writes, hook setup), JavaScript walks the closure and argument graph node by node, calling native code for each node to build a tree of C++ `Serializable` objects. A WeakMap cache maps source objects to their serialized form.
3. The destination runtime unpacks the tree into new JS values. Functions passed back to the RN runtime are kept in a registry so they can be called by ID.
4. Animated props reach the screen two ways: through React's commit (via a commit hook and a props registry) and through direct synchronous updates to native views by tag.
5. Shared state between threads (registries, queues, layout-animation state) is protected by mutexes, some of which are held while JSI values are created.

## 5. Proposed design

### 5.1 Scoped ownership for cross-runtime handles (fixes 1)

**Problem.** A value that crosses runtimes is referenced from a runtime whose GC cannot see the other side. To stay safe the current design keeps strong references (the remote-function registry) or a WeakMap per source object (the serialization cache). Neither has an owner that ends.

**Design.**

- A **handle table** per process holds every cross-runtime object. A handle is `(index, generation)`; looking up a freed or reused slot fails cleanly.
- Every handle is created inside an **ownership scope**:
  - a component scope, opened on mount by the hooks (`useAnimatedStyle`, `useSharedValue`, gesture handlers) and closed on unmount;
  - a call scope for one-shot `runOnUI`/`runOnJS` calls, closed when the call settles;
  - an explicit `createScope()` API for libraries with their own lifetimes (Skia, VisionCamera).
- Closing a scope releases all handles created in it, in both runtimes. Handles can be moved to a longer-lived scope explicitly (`retain(handle, scope)`), never implicitly.
- Debug builds track live handles per scope and warn when a scope's count keeps growing.

**Serialization cache.** Remove the general WeakMap cache. Cache only what is immutable and reused: worklet code, by a hash produced at build time (see 5.2), and values the user explicitly freezes. Everything else is copied by value per call. This removes the source of ~95% of WeakMap entries seen in the GC investigation.

**Compatibility.** Hook-based usage needs no change. Long-lived worklets created outside components (module scope) go to a process scope that never closes, which matches today's behaviour.

### 5.2 Build-time closure capture (fixes 2)

**Problem.** Every call and every shared-value write deep-copies the closure graph at runtime, with a JS-driven, per-node walk. This was the root of the 2025 ANR incident.

**Design.**

- The Babel plugin emits, per worklet, a **capture layout**: the list of captured variables with a kind for each — constant, shared-value reference, worklet reference, plain data, or "unknown" (falls back to runtime copy).
- Worklet code is **registered once** per runtime by hash. A call sends `(code hash, capture block, argument block)`; it never re-sends code.
- **Shared values** become native cells, exposed to each runtime as a host object (hand-written JSI or generated with Nitro Modules; the binding tool doesn't change the semantics):
  - Primitive values (number, boolean) are stored in `std::atomic` cells. Reads and writes from either thread are a single memory access with no serialization and no lock.
  - Object values use **double-buffered immutable snapshots**: a writer builds a new snapshot and swaps a pointer atomically; readers keep whatever snapshot they started with. No reader ever sees a half-written value.
  - Each cell has a version counter. Mappers record the versions they read and re-run only when one changes, which replaces today's per-value listener lists.
- **Limits, stated up front.** Sharing memory removes the copy only for primitives. A JS object can't be shared between two runtimes, so reading an object snapshot still materialises new JS objects in the reader's runtime (cached per snapshot version, so repeated reads in one frame are cheap). Property access through a host object is also slower than a plain JS property, so hot paths should read `.value` once per frame into a local.
- Plain data arguments are encoded into one contiguous block in a single native call (no per-node calls), then decoded on the destination side.
- Mutable captured objects keep today's copy semantics; the layout only decides *how* they are copied, not *whether*.

**Compatibility.** Same JS API. Code that mutates captured objects and expects to see changes on the other runtime already doesn't work today, so semantics don't change.

### 5.3 Actor model for threads; no lock across a runtime call (fixes 3)

**Problem.** Mutexes guard state shared between the JS thread, the UI thread and worker runtimes, and some are held while calling into Hermes, which takes its own lock. Lock order is not written down or checked (#11121 is the concrete instance).

**Design.**

- Each runtime (RN, UI, each worker) is an **actor** that exclusively owns its state. Other threads talk to it only by posting messages to its queue.
- Remaining shared structures (handle table, props registry) are accessed under short locks that never span a call into any JS runtime. The rule is "copy out under the lock, release, then touch JSI".
- Enforcement:
  - in Rust, a `RuntimeAccess` token required for any JSI call, and registry guards that cannot coexist with it in the same scope (compile-time check);
  - in C++, a ranked-lock wrapper that asserts the lock hierarchy in debug and sanitizer builds, plus a check that no registry lock is held on entry to any JSI wrapper.
- Synchronous cross-runtime calls (`runOnUISync`) stay, but are implemented as "post and wait" with a deadlock detector in debug builds (waiting on a runtime that is waiting on you fails fast with a clear error).

### 5.4 Single writer for animated props, with versioned view handles (fixes 4)

**Problem.** React commits and Reanimated's direct updates both write to native views. Views are addressed by tag with no notion of whether the tag is still mounted. Flushes can run re-entrantly inside event dispatch or draw.

**Design.**

- Animated props live in an **overlay layer**: a map from view handle to the latest animated props. It is merged when React Native mounts, through the commit hook today, or RN's shared animation backend if it is stable enough (to verify per RN version).
- When nothing is committing, a frame callback applies the overlay directly — still the same single code path, never from inside event dispatch or a draw pass.
- View handles are **tag + generation**. Unmounting bumps the generation. An update for a stale handle is dropped and counted in a metric; no logging per frame, no stack traces.
- All flushes triggered by events are **posted to the next frame boundary**, never run inside the dispatching call (the same fix Expo shipped for Glide).
- A settled animation writes its final value back into React state through the normal commit path, so a later Fabric re-commit cannot reset it (#9635).
- Exiting/layout animations get an explicit **state machine** (`mounted → exiting → detached → removed`) that owns the view until removal completes, so React Native never sees a view it has already removed (#8422).
- The overlay never writes to JS objects owned by React (no `ref.current` writes on possibly frozen instances).

### 5.5 Typed, versioned protocol and contained failures (fixes 5)

**Problem.** Cross-runtime values are recognised by writable magic properties (`__serializableRef`, `__workletHash`), runtimes get their globals installed lazily, and an uncaught error on the UI runtime is fatal.

**Design.**

- Values are **branded with native state or a private symbol** only native code can create. A JS object can't pretend to be a handle.
- At runtime creation, the JS bundle and the native library exchange a **protocol version**. A mismatch fails at startup with a clear message, not later as `undefined is not a function`.
- A runtime is **fully initialised before its first job**: globals, unpackers and the code registry are installed atomically; jobs queued earlier wait.
- **Per-mapper fault isolation** on the UI runtime: each mapper/frame callback runs inside a catch. On error the mapper is disabled, its view keeps its last good props, and the error is reported to the app's error handler (with the worklet's source location from the build-time hash). Only errors in Worklets' own core code are fatal.
- The same isolation applies to `runOnJS` callbacks: an error is delivered to the caller as a rejected result, not thrown on a foreign thread.

### 5.6 Narrow React Native integration (fixes 6)

**Problem.** Reanimated reaches into private RN internals (reflection paths, `ShadowNode` cloning, commit hooks), so RN/Expo upgrades routinely break it and apps carry patches.

**Design.**

- All RN-specific code goes behind one **adapter interface** with a small number of operations (apply props overlay, observe commit, measure, dispatch event). One adapter per supported RN minor version.
- **Contract tests** for the adapter run against RN nightly in CI, so breakage is found before an upgrade.
- Feature flags that change behaviour (e.g. `ANDROID_SYNCHRONOUSLY_UPDATE_UI_PROPS`) are adapter-internal and covered by the same contract tests in both states.

### 5.7 Declarative transitions as the primary engine

Families 1, 2 and 5 exist because user JS runs on the UI thread. Most animations in a typical app (fades, presses, layout transitions, tickers) don't need that: they are a change of style between two React states. The design makes that the primary path, with worklets as the escape hatch.

**How it works.**

- Developers write ordinary React state and style props plus a transition spec (`transition: { opacity: 200ms ease-out }`, keyframes, or a spring config). No `useSharedValue`/`useAnimatedStyle`/`useEffect`.
- When React commits a new shadow node whose animatable props differ from the mounted ones, the engine (C++, on the UI thread) starts an interpolation from the current *displayed* value to the new committed value. Interrupting a running transition starts from where it is, not from the old committed value.
- Interpolated values are written through the same props overlay as everything else (5.4). There is no separate writer for declarative animations.
- When a transition settles, the final value is already what React committed, so a later re-commit can't reset it.
- Reanimated 4's CSS animations already work roughly this way; the change is to make this the default engine and route it through 5.4's overlay rather than adding another write path.

**Safeguards.** The commit hook is where #8579 (ANRs in `ReanimatedCommitHook`) and #7666 (crash in `ShadowNode::clone`) happen, so the engine follows the same rules as 5.3 and 5.4:

- The commit hook only *records* which props changed and enqueues a message; it never allocates JS values, takes registry locks, or clones shadow trees itself.
- Transitions address views by tag + generation; a transition whose view unmounts is cancelled, not logged.
- Exiting transitions use the layout-animation state machine from 5.4.

**App-side today.** Without waiting for the engine, an app can already move simple animations to Reanimated CSS animations/transitions, `react-native-ease`, or RN `Animated` with the native driver, and use native views (Swift/Kotlin via Expo Modules) for complex, self-contained interactions. This reduces exposure to every bug family while the re-architecture is under way.

### 5.8 Native gesture bindings as a fast path

Many gesture-driven animations are a direct mapping from an input to a style: pan translation to `translateX`, scroll offset to header opacity, pinch scale to `scale`. Today each of these runs a worklet callback per frame.

**Design.**

- Gesture and scroll inputs are exposed as read-only native signals (`pan.translationX`, `scroll.contentOffset.y`).
- A **small, closed set of operators** binds a signal to a style prop entirely in native code: `interpolate` (with clamp/extend), `clamp`, `add`/`multiply`, `diffClamp`, `snapTo` (on release), and `spring`/`decay` on release.
- Bindings are declared in JS once and run without any JS per frame:

  ```tsx
  const pan = usePanSignal();
  <Animated.View style={{ transform: [{ translateX: bind(pan.translationX, clamp(-120, 0)) }] }} />
  ```

- Anything that needs branching, state machines or app logic uses a worklet instead. The binding API is intentionally not extended into a general language.

**Why a closed set and not a full node graph.** Reanimated 1 shipped a general declarative node graph (conditions, blocks, clocks). Software Mansion replaced it with worklets in v2 because real gesture logic was too awkward to express as nodes. The fast path keeps the cheap, common cases native and leaves expressiveness to worklets.

**Gesture Handler coupling.** The signals need an interface from `react-native-gesture-handler` (or RN's own scroll events) but not a merged library; keeping them separate avoids tying two release cycles together. The exact interface is an open question (§9).

## 6. How each incident maps to the design

| Incident | Prevented by |
| --- | --- |
| ANR from shared-value serialization | 5.2 (atomic/snapshot shared values; no per-write closure copy) |
| Long-session GC slowdown, pinned screens | 5.1 (scoped handles, no general WeakMap cache) |
| #9661 remote functions never released | 5.1 |
| #11121 deadlock | 5.3 |
| SDK 57 log flood / #10280 ANR | 5.4 (generation-checked handles, drop and count) and 5.6 (adapter contract tests) |
| Glide mid-callback flush | 5.4 (flush only at frame boundary) |
| #8422 / #7493 exit and enter animation crashes | 5.4 (layout-animation state machine) |
| #9635 value reset by re-commit | 5.4 (write settled values back through commit) |
| FlashList frozen `ref.current` crash | 5.4 (overlay never writes React-owned objects) |
| `JSError` at UI flush, `receiveEvent` crash (#9524) | 5.5 (atomic runtime init, per-mapper isolation) |
| `__serializableRef` forgery | 5.5 (native branding) |
| Recurring upgrade patches | 5.6 |

## 7. Compatibility and migration

Suggested order, each step shippable on its own and each measurable:

1. **Contain failures (5.5 isolation + 5.4 stale-handle dropping).** Smallest change, directly targets the fatal-crash incidents. Measurable as crash-free users.
2. **Fix lock discipline (5.3).** Start with #11121's path; add the debug lock-order checker; fix what it finds.
3. **Scoped handles (5.1).** Introduce scopes in the hooks first; then remove the general serialization cache. Measure WeakMap entry count and GC time over a long session (a long-session repro on devices).
4. **Build-time capture (5.2).** Requires a Babel plugin change and a native call format change; ship behind a flag, compare against the current path on physical devices.
5. **Single-writer overlay (5.4 full) and adapter (5.6).** Largest change; do it after 1–4 have reduced noise in crash data.
6. **Declarative engine on the overlay (5.7).** Route transitions through the single writer and make them the documented default.
7. **Native gesture bindings (5.8).** Start with pan→translate and scroll→style, the most common worklet callbacks in apps; measure how many worklet callbacks they replace.

In parallel, move app animations to existing declarative APIs (5.7, "App-side today") screen by screen, starting with the most performance-sensitive screens.

**API changes.** None required for hook users. New:
- `createScope()`/`retain()` for libraries that hold worklets beyond a component's lifetime;
- a stricter error-reporting callback for disabled mappers;
- transition specs on style props as the default animation API;
- gesture/scroll signals and `bind()` with a closed operator set.

## 8. Language choice

Language matters less than design here. Porting the current design to another language keeps its bug families; keeping a second copy of every value in the new language's storage (instead of replacing the old objects) also costs time and memory.

For this design:

- **Rust helps** with 5.3 (thread-safety rules and guard tokens make "no lock across a JSI call" a compile-time check) and 5.1 (ownership of handles). It also removes a class of memory-safety crashes.
- **Rust doesn't help** with 5.2, 5.4, 5.5 or 5.6; those are design changes that work the same in C++.
- **Rule for either language:** each piece of state has exactly one owner. Don't keep a C++ object and a Rust copy of the same value.

Recommendation: implement steps 1–4 in C++ (upstreamable, lowest risk). Revisit Rust for the handle table and runtime actors (5.1, 5.3) once the design is proven, as a contained module with a batch-oriented boundary, not per-node calls.

## 9. Alternatives considered

These came from a proposed "modern rewrite" architecture. Parts were adopted (atomic shared values in 5.2, declarative-first engine in 5.7, native gesture bindings in 5.8); the rest were rejected or deferred for the reasons below.

| Alternative | Decision | Reason |
| --- | --- | --- |
| Replace the UI-thread JS runtime with Static Hermes ahead-of-time compilation | Deferred | Compiling a worklet changes how its code runs, not where its data lives: closures still capture values from the RN runtime, which compiled code on another thread can't touch, so data still has to move. Compiled code that allocates JS objects still runs under Hermes' GC, so it doesn't remove GC pauses. Revisit when Static Hermes is production-ready in RN apps; the realistic target is a typed, non-allocating worklet subset compiled to native functions. |
| "Zero-copy" shared values for all types via shared C++ memory | Adopted for primitives only | JS objects can't be shared between runtimes, so object reads always materialise per-runtime values. 5.2 uses atomics for primitives and versioned snapshots for objects. |
| A general C++ expression/node graph replacing worklets for gestures | Rejected; closed-operator fast path instead (5.8) | This is essentially Reanimated 1's node API, which was replaced by worklets because real gesture logic was too hard to express as nodes. |
| Merge Gesture Handler and Reanimated into one native library | Rejected | Couples two release cycles and owners. A signal interface between them gets the same per-frame benefit. |
| Write layout props through the shadow tree and visual props directly to native layers (`CALayer`/`RenderNode`) as two independent paths | Rejected as stated; kept as one writer (5.4) | This is close to today's split, and it is the source of bug family 4: the Android direct path produced the SDK 57 log flood/ANR (#10280), and the split causes re-commit resets (#9635). The fast native path stays, but behind the single overlay with generation-checked handles and settled values written back through commit. |
| Evaluate transitions by intercepting the commit diff with no extra constraints | Adopted with safeguards (5.7) | The commit hook is where #8579 and #7666 occur; the hook must only record and enqueue, never allocate JS values, lock registries or clone trees. |

**Overall.** These alternatives mostly target per-frame performance. The production incidents are mostly reliability problems (ownership, locking, failure containment, upgrade surface), which this design addresses first; performance changes come after (§7).

## 10. Risks and open questions

- **Scope inference.** Can hooks always tell which component scope they belong to (e.g. worklets created in callbacks, context providers)? Needs a survey of real apps and common libraries (Skia, Gesture Handler, FlashList).
- **Capture analysis limits.** Dynamic captures (computed property access, `eval`-like patterns) must fall back to runtime copy; measure how often that happens in real apps.
- **RN animation backend maturity.** Whether RN's shared animation backend is stable enough to host the overlay on the RN versions apps ship needs checking per version.
- **Upstream appetite.** Steps 1–3 look upstreamable; 4–5 change internal formats and may need Software Mansion's buy-in or a fork.
- **Declarative coverage.** What share of an app's animations can move to transition specs or gesture bindings? An audit of `useAnimatedStyle` call sites would replace guesses (a common claim is ~80%) with a number.
- **Gesture signal interface.** Which events `react-native-gesture-handler` and RN scroll views can expose as native signals without a library merge, and on which versions.
- **Object reads from shared values.** Whether per-version caching of materialised snapshots (5.2) is enough for hot paths, or whether common shapes (points, colors, transforms) need native host-object views.
- **Static Hermes.** Track production readiness; reassess compiling a typed worklet subset (§9) once it ships in RN.
- **Measurement.** Every step needs before/after numbers on physical devices; simulator and emulator results alone are too noisy to decide on (differences under about 15% are noise).

## 11. Sources

- Upstream issues: https://github.com/software-mansion/react-native-reanimated/issues — #3062, #3304, #4613, #5442, #5445, #5800, #7493, #7666, #8422, #8579, #9524, #9635, #9661, #10280, #10499, #11121.
