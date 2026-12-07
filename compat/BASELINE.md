# Baseline compatibility results

Upstream runtime suites (pinned tag `4.8.0`) run by `device/scripts/run-suites.mjs` against the **published** baseline: `react-native-worklets@0.14.0` + `react-native-reanimated@4.8.0`, React Native 0.88.1, Hermes, New Architecture, Debug builds, Bundle Mode off, published Babel plugin. Recorded 2026-12-01.

| Platform | Device | Library | Passed | Failed | Skipped | Duration |
| --- | --- | --- | ---: | ---: | ---: | ---: |
| iOS | iPhone 16 Pro simulator, iOS 18.2 | Worklets | 897 | 0 | 14 | 67 s |
| iOS | iPhone 16 Pro simulator, iOS 18.2 | Reanimated | 320 | 0 | 0 | 118 s |
| Android | `bench-api35` emulator (Pixel 7, API 35, arm64) | Worklets | 901 | 0 | 10 | 75 s |
| Android | `bench-api35` emulator (Pixel 7, API 35, arm64) | Reanimated | 320 | 0 | 0 | 125 s |

### Same baseline, built with the clean-room Babel plugin

`packages/worklets-babel-plugin` in place of the published plugin (published runtime unchanged), recorded 2026-12-01:

| Platform | Library | Passed | Failed | Skipped |
| --- | --- | ---: | ---: | ---: |
| iOS 18.2 simulator | Worklets | 897 | 0 | 14 |
| iOS 18.2 simulator | Reanimated | 320 | 0 | 0 |
| Android API 35 emulator | Worklets | 901 | 0 | 10 |
| Android API 35 emulator | Reanimated | 320 | 0 | 0 |

Identical to the published plugin. The Worklets iOS run was repeated twice with the same result.

**Known flake:** twice, a full Worklets run crashed the app inside React Native's `Scheduler::uiManagerDidFinishTransaction` (SIGSEGV) during the reload suite, both times as the first suite right after a Metro restart. The reload suite then passed 3/3 alone with our plugin and 2/2 with the published one, and the full suite passed in the next two runs. Treat as a React Native reload-teardown flake until it reproduces on a warm Metro; the driver now reports an app crash within 30 s instead of hanging.

Skipped tests are skipped by the suites themselves (Bundle-Mode-only and platform-specific tests); they are not exclusions.

**Compatibility gate for a candidate:** the same counts on both platforms, with zero failures, after applying `exclusions.json`. A candidate may pass tests the baseline skips; it may not skip tests the baseline passes.

## What it took to get here

- Static feature flags from upstream's test app (`RUNTIME_TEST_FLAG` etc.) in `device/app/package.json`. Without them 10 Worklets tests (reload hooks, microtask draining) and 16 Reanimated layout-animation tests fail, because those tests call hooks compiled in only under the flag.
- The native test helper in `compat/runtime-test-observer`.
- Not registered: upstream's headless cold-start suite (Android, needs an app-level headless service).
