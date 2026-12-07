# Device benchmark baseline

Published `react-native-worklets@0.14.0` + `react-native-reanimated@4.8.0`, React Native 0.88.1, Hermes bytecode (**Release** builds), clean-room Babel plugin, workloads from `device/app/bench/workloads.ts` on a worker runtime (`createWorkletRuntime`). Recorded 2026-12-01 with `device/scripts/run-bench.mjs --launches 3`, 200 samples after 50 warm-up per workload. Raw JSONL stays in `results/` (not committed).

## Median µs per operation (launches 2 and 3 pooled)

Sync samples are batches of 10 `runOnRuntimeSync` calls; async samples are single `runOnRuntimeAsync` calls with one request outstanding. "Fresh" inputs were never serialized before; "reused" inputs are the same object every call.

| Workload | iOS 18.2 simulator (iPhone 16 Pro) | Android API 35 emulator (Pixel 7, arm64) |
| --- | ---: | ---: |
| sync/noop | 9.1 | 10.7 |
| sync/tiny-capture (fresh) | 14.7 | 19.1 |
| sync/arguments-roundtrip (fresh) | 694.9 | 840.4 |
| sync/arguments-roundtrip (reused) | 344.3 | 447.7 |
| sync/closure-roundtrip (fresh) | 704.7 | 866.9 |
| sync/closure-roundtrip (reused) | 285.5 | 387.9 |
| sync/wide-object (fresh) | 502.2 | 599.4 |
| sync/wide-object (reused) | 246.6 | 338.4 |
| async/noop | 24.1 | 111.1 |
| async/tiny-capture (fresh) | 32.6 | 132.1 |
| async/arguments-roundtrip (fresh) | 653.2 | 1037.2 |
| async/arguments-roundtrip (reused) | 350.6 | 595.5 |
| async/closure-roundtrip (fresh) | 665.7 | 1046.4 |
| async/closure-roundtrip (reused) | 312.1 | 545.8 |
| async/wide-object (fresh) | 492.5 | 743.6 |
| async/wide-object (reused) | 267.1 | 466.4 |

Scenarios (each launch): `shared-write-storm` 67–72 ms (iOS) and 76–90 ms (Android) for 100,000 `Synchronizable.setBlocking` writes with 100 worklet reads, 0 stale reads; `error-containment` 1,000/1,000 errors intact and runtime healthy on both; `closure-churn-retention` 20,000 one-shot worklets in 1.1–1.2 s (iOS) and 3.0–3.2 s (Android) with the RN heap smaller after GC than before (no RN-side retention visible; worker-runtime and native memory are not measured).

## What the numbers say about the current design

- Fixed per-call cost is small (sync no-op ≈ 9–11 µs), but **serialization dominates any real payload**: a mixed payload of 32 rows plus ~4 KiB of binary costs 0.7–0.9 ms per sync round trip, ~75× a no-op.
- **Reused inputs are about 2× faster than fresh ones** across payload workloads: the serialization cache helps, which is also what retains memory in long sessions (design doc §5.1–5.2).
- Async calls on Android carry ~100 µs of scheduling cost per call versus ~24 µs on iOS.

## Noise (A/A, same build)

- **Launches 2 vs 3:** mean |Δ| 2.6% on iOS (max 7.8%) and 4.3% on Android (max 15.4%); the IQR rule flagged 1 of 16 workloads on iOS and none on Android.
- **Launch 1 is an outlier:** on iOS it was ~9% slower on async fresh-payload workloads; on the emulator it was 25–40% *faster* on async and payload workloads (likely host CPU state before the run). The IQR rule flagged these as differences although the build was identical.

Rules that follow (also in `docs/PROTOCOL.md`):

1. Discard the first launch after install or after any build.
2. Alternate implementations across at least 3 launches each and pool launches 2+.
3. On simulators/emulators treat differences under ~15% as noise even when the IQR rule flags them; decide on physical devices.
