# Device harness

A React Native **0.88.1** app (`device/app`, New Architecture, Hermes) that runs the **upstream** Worklets and Reanimated runtime test suites (ReJest) from the pinned submodule, against whichever Worklets implementation it is built with. Today it builds against the published baseline (`react-native-worklets@0.14.0`, `react-native-reanimated@4.8.0`).

## Layout

| Path | What |
| --- | --- |
| `app/` | The app. Our own shell; dependencies at upstream's versions for the suites (Gesture Handler, Screens, Navigation, SVG, FlashList, Nitro + MMKV, axios). |
| `app/index.js` | Registers the upstream `AutoRunApp` for the library named in `app/runtime-tests.config.json` (`worklets` or `reanimated`). |
| `app/metro.config.js` | Loads ReJest and the suites straight from `third_party/reanimated/apps/common-app` (no copies); their imports resolve from `app/node_modules`. Inline requires on, as upstream. |
| `app/package.json` → `reanimated` / `worklets` | Static feature flags copied from upstream's test app. `RUNTIME_TEST_FLAG` compiles in test-only hooks the suites need; without it 10 Worklets and 16 Reanimated tests fail. |
| `../compat/runtime-test-observer` | Native helper TurboModule the suites call (test glue adapted from upstream with attribution), autolinked into the app. |
| `scripts/run-suites.mjs` | Our driver. Speaks ReJest's WebSocket protocol, launches the app, writes `results/compat-<platform>-<library>-<impl>.json` + `.log`. |

Bundle Mode is not enabled (milestone 1 scope), so Bundle-Mode-only tests report as skipped.

## One-time setup

```bash
cd device/app
npm install
(cd ios && LANG=en_US.UTF-8 LC_ALL=en_US.UTF-8 pod install)   # CocoaPods needs a UTF-8 locale
```

Re-run `pod install` (iOS) or rebuild (Android) after changing static feature flags or native dependencies.

## Build and run

Start Metro (Debug builds load JS from it; the driver listens on Metro's port + 1, i.e. 8082):

```bash
cd device/app && npx react-native start --port 8081
```

**iOS simulator** (iPhone 16 Pro, iOS 18.2 used for the baseline):

```bash
cd device/app
xcodebuild -workspace ios/BenchApp.xcworkspace -scheme BenchApp -configuration Debug -sdk iphonesimulator \
  -destination 'id=<UDID>' -derivedDataPath ios/build/dd ONLY_ACTIVE_ARCH=YES build
xcrun simctl install <UDID> ios/build/dd/Build/Products/Debug-iphonesimulator/BenchApp.app
node ../scripts/run-suites.mjs --platform ios --udid <UDID> --library worklets
```

**Android emulator** (API 35 arm64, AVD `bench-api35`):

```bash
cd device/app/android && ./gradlew assembleDebug -PreactNativeArchitectures=arm64-v8a
adb install -r app/build/outputs/apk/debug/app-debug.apk
adb reverse tcp:8081 tcp:8081
node ../../scripts/run-suites.mjs --platform android --library worklets
```

Switch library by editing `app/runtime-tests.config.json` (`{ "library": "reanimated" }`); Metro reloads it. Use `--only "suite name,other suite"` to run a subset.

## Benchmarks

`device/app` has a third mode, `bench` (`app/runtime-tests.config.json`: `{ "library": "bench" }`), that runs the host workload matrix and the bug-family scenarios on the upstream API (`app/bench/workloads.ts`: `runOnRuntimeSync` / `runOnRuntimeAsync` on a worker runtime, `createSynchronizable`). It reuses the repo's payload generators and stats (`src/`), so device and host records share one schema.

```bash
node device/scripts/run-bench.mjs --platform ios --udid <UDID> --impl baseline --launches 3
node device/scripts/run-bench.mjs --platform android --impl baseline --launches 3
npm run compare -- --baseline baseline results/bench-*.jsonl
```

Release builds: `xcodebuild … -configuration Release …` (iOS) and `./gradlew assembleRelease -PreactNativeArchitectures=arm64-v8a` (Android). The app's manifest sets `usesCleartextTraffic="true"` so Release builds can reach the driver over `ws://localhost` (test-only app). Results: `docs/DEVICE-BASELINE.md`.

Each launch is a cold app start. **Use Release builds for numbers**: Debug runs JS from Metro with dev checks on and is only for checking the pipeline. Release builds need `hermesc` (Hermes bytecode compiler); on machines with binary allowlisting (e.g. Santa) it must be approved first.

## Device gates

A fourth mode, `gates` (`app/runtime-tests.config.json`: `{ "library": "gates" }`), runs regression gates for the failure families a real production app hit and the suites missed. They use only the public Worklets/Reanimated API, so they apply to any implementation. Memory and per-thread CPU are measured from outside the app by the driver (Android: `dumpsys meminfo` and `/proc/<pid>/task/*/stat`; iOS simulator: `footprint` and process CPU, best effort), at sample points where the app pauses.

| Gate | What it does | Fails when |
| --- | --- | --- |
| `device/events-during-sync` | 45 s of native scroll events on the UI thread (`useAnimatedScrollHandler`, scrolled every frame by `scrollTo`) while the JS thread loops `runOnUISync` | the app crashes (two threads inside the UI runtime), no events arrive, or a synchronous read is inconsistent |
| `device/many-worklets` | 1,500 distinct generated worklets (`app/gates/generatedWorklets.ts`, from `scripts/gen-gate-worklets.mjs`), each run once on the UI runtime | memory per worklet is far above the baseline's (relative) |
| `device/mount-churn` | 15 cycles of mounting and unmounting 200 rows whose `useAnimatedStyle` captures a shared graph of 20 module-level worklets (`app/gates/sharedGraph.ts`) | mount time, UI/JS-thread CPU or memory growth after the first cycle is far above the baseline's (relative) |
| `device/live-data` | 20 views whose shared values get fresh 300-number arrays every 250 ms, with a UI-thread frame meter for 10 s | fps, frame time or CPU is far worse than the baseline's (relative) |

```bash
# once per implementation: switch, set the mode, build Release, install
node device/scripts/use-impl.mjs baseline            # or a candidate name
echo '{ "library": "gates" }' > device/app/runtime-tests.config.json
(cd device/app/android && ./gradlew assembleRelease -PreactNativeArchitectures=arm64-v8a)
adb -s emulator-5554 install -r device/app/android/app/build/outputs/apk/release/app-release.apk
# run: every gate gets its own cold launch, repeated --launches times; exit code 3 if any gate failed its absolute check
node device/scripts/run-gates.mjs --platform android --serial emulator-5554 --impl baseline --launches 2
```

Each record is one gate in one launch: `{"type":"gate","id","impl","platform","launch","metrics":{...},"absolute":{"ok","reason"?},"samples":{...}}`. `metrics` holds the gate's own numbers plus the driver's phase metrics (`uiThreadCpuMs`, `jsThreadCpuMs`, `renderThreadCpuMs`, `processCpuMs`, `pssDeltaKb`, `nativeDeltaKb`, `wallMs`; prefixed by the phase name for secondary phases). `absolute.ok` is the gate's implementation-independent check; the relative checks compare a candidate's records with the baseline's on the same device. A crash during a gate is recorded as `absolute.ok: false`. Regenerate the worklets module with `node device/scripts/gen-gate-worklets.mjs`.

## Baseline results

See `compat/BASELINE.md`.

## Switching the Worklets implementation

```bash
node device/scripts/use-impl.mjs <candidate-name>   # candidates/<name>, a package named react-native-worklets
node device/scripts/use-impl.mjs baseline           # published react-native-worklets@0.14.0 (the committed default)
```

The script rewrites `app/package.json`, runs `npm install` and `pod install`. Then restart Metro with `--reset-cache` and rebuild both native apps. Pass the same name as `--impl` to the suite and benchmark drivers so results are labelled.

**Troubleshooting:** after switching between Debug and Release iOS builds, linking can fail with undefined React Native symbols (`facebook::react::Sealable`, `ShadowNode::getDebugName`): the prebuilt React Native core kept the wrong flavor. Fix: `rm -rf ios/Pods/React-Core-prebuilt ios/Pods/ReactNativeDependencies ios/Pods/hermes-engine ios/build/rncore-facades ios/build/rndeps-facades`, `pod install`, rebuild.

## Not done yet

- **Physical devices.**
