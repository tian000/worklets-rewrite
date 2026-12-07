# Gate reference records

Raw `{"type":"gate"}` records for the reference implementations, recorded 2026-12-03. Use them as baselines for `scripts/gates-compare.mjs`, or re-record your own on the same machine and device.

- **`desktop-reference.jsonl`:** the host-jsi reference core, release preset, Apple Silicon, 3 launches.
- **`android-published-0.14.0.jsonl`:** published `react-native-worklets@0.14.0` on the `bench-api35` emulator (device app on RN 0.88.1), 2 launches of `events-during-sync`, `many-worklets` and `live-data`.
- **`android-mount-churn-published-0.14.0.jsonl`:** the current 30-cycle `mount-churn`, 3 launches.
- **`android-curve-published-0.14.0.jsonl`:** the opt-in `mount-churn-curve` diagnostic, 40 cycles.

```bash
node scripts/gates-compare.mjs --candidate results/gates-desktop-<candidate>.jsonl --baseline compat/gates-validation/desktop-reference.jsonl
node scripts/gates-compare.mjs --candidate results/gates-android-<candidate>.jsonl \
  --baseline compat/gates-validation/android-published-0.14.0.jsonl,compat/gates-validation/android-mount-churn-published-0.14.0.jsonl
```

Device numbers depend on the emulator and the host's load. For a verdict that matters, record the baseline yourself, interleaved with the candidate, on the same device.
