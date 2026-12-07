# Measurement protocol

The point of this repo is to make decisions from data. These rules exist because earlier work produced results that were easy to misread.

## Levels of evidence

| Level | Where | Good for | Not good for |
| --- | --- | --- | --- |
| Host | Node on a laptop (`npm run bench`) | Comparing designs quickly; allocation counts; catching regressions while iterating | Predicting phone latency or memory under Hermes |
| Simulator/emulator | Device harness (planned) | Checking behaviour in a real RN app; rough relative timings | Absolute numbers; memory |
| Physical device | Device harness (planned) | Go/no-go decisions | — |

A candidate can be **rejected** on host data (if it's clearly worse in design-level terms like allocations or retained handles). It can only be **adopted** on physical-device data.

## Running comparisons

1. **Conformance first.** `BACKEND=<name> npm test` must pass.
2. **Same everything.** Same machine, same Node version, same power state, nothing else heavy running. On devices: same model, OS, build configuration (Release), JS engine and bundle mode.
3. **Alternate order.** Use `--rounds 4` or more with two or more backends; the runner alternates order each round.
4. **Enough samples.** Default is 200 samples after 50 warm-up samples. Increase for noisy workloads; never reduce below 100 for a reported result.
5. **Use `--expose-gc`** (the `bench` script does) so scenario metrics after forced GC are meaningful.

## On simulators, emulators and devices

- Use **Release** builds (Hermes bytecode, embedded bundle). Debug numbers are only for checking the pipeline.
- **Discard the first launch** after an install or build; pool launches 2 and later. An A/A run showed launch 1 differing by 9% (iOS simulator) to 25–40% (Android emulator) from later launches of the same build (`docs/DEVICE-BASELINE.md`).
- Alternate implementations across launches (A B A B …), at least 3 launches each.
- Expect launch-to-launch noise of ~3–4% mean and up to ~15% on individual workloads on simulators/emulators. Treat smaller differences as inconclusive there even if `compare` flags them; use `npm run compare -- --by-run` on a single build to measure the noise floor before trusting a comparison.

## Reading results

- Compare **medians** and look at p95; never means alone.
- `npm run compare` reports a difference only when interquartile ranges don't overlap. "overlap" means inconclusive, not "the same".
- Sync samples are batches of 10 calls; their distribution is of batch averages. Async samples are single calls with one request outstanding: latency, not throughput.
- "Fresh" inputs were never seen by the backend before the call; "reused" inputs are the same objects every call, so caches can help.
- Fresh inputs are pre-built in pools before timing. Their allocation is outside the timer; serialization, destination values and result copies are inside it.
- Natural GC still happens during timing. A candidate that allocates more will show it as tail latency.

## Allocation and memory

- Report allocation counts and bytes for native experiments (`native/rust-host-template` counts them).
- Host heap deltas (`heapUsedDeltaBytes`) cover only the calling isolate and are noisy. Use `liveHandles` and backend counters as the primary retention signal.
- On devices, process memory (RSS/PSS) is whole-app and includes caches; it is not live heap size. Use native profilers (Instruments Allocations, Android heap profiling) for attribution, and say what was and wasn't measured.

## Writing it up

In the candidate's `NOTES.md`, include: exact commands, environment, the compare table, conformance result, and a conclusion that says what the data does and doesn't show. Raw `results/*.jsonl` stay out of git.
