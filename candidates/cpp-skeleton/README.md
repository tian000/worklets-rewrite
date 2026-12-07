# cpp-skeleton

A drop-in **package shape** for `react-native-worklets` 0.14 with no implementation yet: the starting point for a C++ rewrite. Everything here is clean-room (see `AGENTS.md`).

What already works:

- **Package identity:** named `react-native-worklets`, version `0.14.0-skeleton.0` (a prerelease, which Reanimated 4.8's version check accepts).
- **JS API:** `src/index.ts` exports all 92 names of the 0.14.0 interface, typed against `@bench/worklets-api`. `RuntimeKind` and `UIRuntimeId` are real; every other value throws `NotImplementedError` when used. Passes `npm run check-surface`.
- **C++ API Reanimated compiles against:** `Common/cpp/worklets/Compat/StableApi.h` (stable API `0.12.1`) with stub implementations in `StableApi.cpp` (they throw `std::logic_error`, except `Serializable::undefined()`, `getWeakRuntimeFromJSIRuntime()` and `JSIValueToStdString()`).
- **iOS:** CocoaPod `RNWorklets` exposing `worklets/Compat/StableApi.h` under `Headers/Public/RNWorklets`.
- **Android:** Gradle project `:react-native-worklets` building `libworklets.so` with CMake and publishing it as prefab package `react-native-worklets` / module `worklets`; `com.bench.worklets.WorkletsPackage` for autolinking.

Verified (2026-12-01) in `device/app`: **Reanimated 4.8.0 compiles and links against this package on both platforms** (`libreanimated.so` has `NEEDED libworklets.so`), the app launches, and the first Worklets call the suites make fails with `[worklets cpp-skeleton] isBundleModeEnabled is not implemented yet` on the iOS simulator and the Android emulator. No suites pass yet; that is the work.

## Use it in the device app

```bash
node device/scripts/use-impl.mjs cpp-skeleton   # switch (npm install + pod install)
# restart Metro with --reset-cache, then rebuild iOS and Android
node device/scripts/use-impl.mjs baseline       # switch back
```

## Desktop harness

`host/` adapts this candidate to the desktop Hermes/JSI harness (`host-jsi/`): it compiles `Common/cpp` against the host's JSI and installs a `__core` whose calls throw "not implemented". Implement `__core` on top of the candidate's runtime and serialization code to iterate without a simulator:

```bash
cmake -S host-jsi -B host-jsi/build/cpp-skeleton -G Ninja -DCMAKE_BUILD_TYPE=Release -DBENCH_CORE=$PWD/candidates/cpp-skeleton/host
cmake --build host-jsi/build/cpp-skeleton
```

## Develop

```bash
npm test -w react-native-worklets          # tsc + API surface check for this package
npm run generate -w react-native-worklets  # regenerate src/index.ts stubs from packages/worklets-api/surface.json
```

Suggested order (matches `docs/DESIGN.md` §7, and what the suites hit first):

1. JS-side utilities that need no native code (`isBundleModeEnabled`, `getRuntimeKind`, `isWorkletFunction`, feature flags), so the ReJest runner starts.
2. A TurboModule / JSI install path (`apple/`, `android/src/main/cpp`) that creates the UI runtime and installs the runtime globals listed in `docs/INTERFACE.md` section 3.
3. Serialization and `runOnUI` / `runOnRuntime*`, then shared values and synchronizables.
4. The `StableApi.h` functions Reanimated calls (holders, `scheduleOnUI`, `runSyncOnRuntime`, `installRequestAnimationFrame`).

Track progress with the suites (`device/scripts/run-suites.mjs`) against `compat/BASELINE.md`, and performance with `device/scripts/run-bench.mjs` against `docs/DEVICE-BASELINE.md`.
