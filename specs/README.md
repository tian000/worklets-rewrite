# Protocol specs (TLA+)

Every concurrent protocol in a candidate is written down here as a small TLA+ model and checked with TLC **before** the C++ for it is written. This is principle P1 in `docs/PRINCIPLES.md`. Run all of them:

```bash
specs/check.sh             # downloads tla2tools.jar once into specs/.tools (runs on the installed JDK)
specs/check.sh Lifecycle   # one spec
```

## Why

Concurrent protocols encoded as independent flags give different code paths different answers to the same question, and they leave windows between a check and the action that depends on it. The bugs that result are interleavings of individually correct steps. TSan can't see them (they are not data races) and the suites rarely hit them. TLC enumerates every interleaving of a small model and finds them in seconds.

`runtime-lifecycle/Lifecycle.tla` is the template: a worker runtime's lifecycle as one explicit state machine. "May I schedule?" and "enqueue" are a single transition, so the classic race can't happen. In that race, `schedule()` checks, `teardown()` destroys a runtime that has no thread yet, and the late job starts a thread nobody stops. The model checks safety (no orphan thread), legal transitions only, and liveness (teardown completes).

## Implemented specs (7/7 green under `specs/check.sh`)

All 7 models are checked with TLC `-coverage 1` (failing if any non-`Done` action has 0 hits, preventing vacuously true invariants) and mirrored 1:1 in `candidates/frame-core/Common/cpp/worklets/StateMachines/`:

| Spec | File | State and events modeled | Invariants checked |
| --- | --- | --- | --- |
| `runtime-lifecycle` (worker) | `specs/runtime-lifecycle/Lifecycle.tla` | create, schedule, thread start, abort, teardown, destroy | No orphan thread; no job runs after destroy; teardown completes; one answer to "alive?" |
| `runtime-lifecycle` (UI/RN) | `specs/runtime-lifecycle/RuntimeLifecycle.tla` | worker, UI, and RN runtime lifecycle variants | Same safety + liveness invariants across all three runtime variants |
| `runtime-ownership` | `specs/runtime-ownership/Ownership.tla` | sync calls (`runOnUISync`, `runOnRuntimeSync`, nested), native UI access, worker jobs, frame callbacks | **Never two threads inside one runtime**; cyclic A↔B deadlock detected cleanly; nested reentry releases correctly |
| `release-queue` | `specs/release-queue/ReleaseQueue.tla` | cross-thread release pushes, wake coalescing, owner-thread drain, runtime death | Every pushed release is eventually processed or discarded with the runtime; dropped wake cannot strand later releases |
| `async-call` | `specs/async-call/AsyncCall.tla` | schedule with resolve/reject, run, settle, abort, drop, runtime destroyed mid-call, RN reload | Settles exactly once or is dropped; no settle into a dead runtime; promise retained only while pending |
| `shareable-host` | `specs/shareable-host/ShareableHost.tla` | create, host on first use, guest copies, sync/async get/set, last guest released, host destroyed | No ownership cycle; no access to a destroyed host; values not lost while a guest exists |
| `run-loop` | `specs/run-loop/RunLoop.tla` | jobs, microtasks, timers, rAF + finalizers, frame requests, halt | Exact run-loop ordering; no frame requested after halt |

## Mirroring the spec in C++

- **One `enum class` per machine.** Its values are the spec's states. Derive predicates from it (`isAlive()`, `acceptsJobs()`); never store them as separate flags.
- **One transition function per machine,** under one lock (or one atomic compare-and-swap where the spec is a single variable). It asserts in debug builds that `(from, event) → to` is in the spec's legal-transition table.
- **"Check then act" is one transition.** If the spec does it in one step, the code must too.
- **A transition-table test** covers every `(state, event)` pair: legal ones reach the right state, illegal ones assert.
- **A desktop interleaving test** races the spec's events in `host-jsi` under TSan.
- **Unreachable states fail loudly,** never with a quiet default such as returning `undefined`.

## Conventions

- **Files:** `Name.tla` with `Name.cfg` (constants, `SPECIFICATION`, `INVARIANT`, `PROPERTY`). Keep models small: bound counts with constants (2–3 jobs or callers), and use `-workers auto`.
- **Known-bad designs:** to keep a counterexample reproducible (for example a design you rejected), write it as its own spec and put `Expected result: TLC finds a violation` in its header. `check.sh` then passes only when TLC finds the violation.
- **Where they're checked:** `specs/check.sh` is part of a candidate's gates. Keep it green, like `npm test`.
