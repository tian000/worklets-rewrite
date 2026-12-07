# Result schema (v1)

Benchmarks write JSON Lines: one record per workload per backend per round. The TypeScript type is `BenchRecord` in [src/harness/record.ts](../src/harness/record.ts); the Rust template writes the same shape.

| Field | Meaning |
| --- | --- |
| `type` | Always `"worklets-rewrite-bench"`. |
| `schemaVersion` | `1`. Bump when a field's meaning changes. |
| `runId` | Run timestamp plus round suffix (`-r0`, `-r1`, …). |
| `timestamp` | ISO time the record was produced. |
| `backend` | `{ name, version }` from the backend. Results are grouped by `name`. |
| `environment` | `engine` (`node`, `hermes`, `rust-native`…), `engineVersion`, `platform`, `arch`, `cpu`, `target` (`host` / `device` / `simulator` / `emulator`), `buildConfiguration`. |
| `workload` | `id` (e.g. `sync/arguments-roundtrip/fresh`), `kind` (`latency` / `scenario`), `mode`, `captures` (`fresh` / `reused` / `none`), `description`. |
| `method` | `warmupSamples`, `samples`, `opsPerSample`, `timer`. |
| `msPerOp` | Distribution of milliseconds per operation across samples: `count, min, p25, median, p75, p90, p95, p99, max, mean, stddev`. `null` for scenarios and native records (recomputed from `rawSampleMs` by `compare`). |
| `rawSampleMs` | Per-sample totals in ms, **not** divided by `opsPerSample`. |
| `metrics` | Scenario results and backend counters (`backend.liveHandles`, …), or native `allocsPerOp` / `bytesPerOp`. |
| `notes` | Caveats that apply to this record. |

The device harness must emit the same schema with `target` set accordingly, so `npm run compare` works across host and device files (it warns when environments are mixed).
