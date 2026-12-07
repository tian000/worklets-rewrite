# Upstream pin

Compatibility is measured against one fixed upstream release so results are reproducible.

| Item | Version | Why |
| --- | --- | --- |
| Upstream checkout (`third_party/reanimated`) | tag `4.8.0`, commit `9262dae6a2f9ac39aab74f31dc83ce1d4363292a` (2026-11-19) | Source of the upstream test suites and the public API/type surface. Shallow git submodule. |
| `react-native-reanimated` (baseline, npm) | `4.8.0` | Latest stable Reanimated. |
| `react-native-worklets` (baseline, npm) | `0.14.0` | Reanimated 4.8.0 requires `0.14.x`; `0.14.0` is the latest published 0.14 release (a `worklets-0.14.1` tag exists but is not on npm as of 2026-12-01). |
| React Native (device app) | `0.88.1` | Latest stable inside the supported range `0.87 – 0.89`. Upstream's own example app uses `0.89.0-rc.2`; we avoid release candidates. |
| Reanimated → Worklets C++ stable API | `0.12.1` | Reanimated 4.8.0 `static_assert`s `WORKLETS_STABLE_API_VERSION == "0.12.1"`. A C++ candidate must provide this exact version. |

## Known mismatch

The upstream tests at `4.8.0` were written against Worklets `0.14.0-main`, and the baseline is the published `0.14.0`. Expect them to agree; if a suite fails on the baseline, record it in `compat/exclusions.json` with the reason "fails on baseline" rather than treating it as a candidate failure.

## How to use the checkout

```bash
npm run submodules   # git submodule update --init --depth 1
```

Only `compat/` and `device/` may reference `third_party/reanimated` (enforced by `npm run check:clean-room`). Implementation code must never import from it.

## Changing the pin

1. Pick a stable Reanimated tag and the Worklets/RN versions its `package.json` peers require.
2. `git -C third_party/reanimated fetch --depth 1 origin tag <tag> && git -C third_party/reanimated checkout <tag>`.
3. Update this table, the device app's dependencies, and `compat/exclusions.json`.
4. Re-run the baseline suites on both platforms before comparing any candidate.
