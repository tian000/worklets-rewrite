# Interface a drop-in Worklets replacement must provide

Pinned to `react-native-worklets` **0.14.0** and `react-native-reanimated` **4.8.0** (see [UPSTREAM-PIN.md](UPSTREAM-PIN.md)).

A candidate replaces the `react-native-worklets` package (JS, Babel plugin, native code) while the published, unmodified Reanimated runs on top of it. This page lists everything other code depends on. Anything not listed here is upstream-internal and a candidate is free to do differently.

**How this was established (clean-room):** from the published type declarations, the public docs, the declarations in the C++ header Reanimated includes, Reanimated's build scripts, and black-box observation of the published Babel plugin's output. Upstream runtime and plugin *source* was not used to write this page and must not be used to implement it.

---

## 1. JavaScript API

- **Package name and version.** The candidate is installed as `react-native-worklets` and its `package.json` version must be `0.14.x` (or a prerelease). Reanimated's build runs `scripts/validate-worklets-build.js`, which reads `require('react-native-worklets/package.json').version` and checks it against Reanimated's `compatibility.json` (`4.8.x → 0.14.x`).
- **Exports.** 92 exports from the package root: 69 values and 23 type-only. The authoritative list with declared types is [`packages/worklets-api/surface.json`](../packages/worklets-api/surface.json); the declarations are in `packages/worklets-api/types/`.
  - Check a candidate with `node packages/worklets-api/scripts/check-surface.ts <candidate entry>`.
  - Re-export enums from `@bench/worklets-api/enums` (`RuntimeKind`: `ReactNative = 1`, `UI = 2`, `Worker = 3`) so signatures that use them type-check.
- **Subpath entry points other packages or apps use:**
  - `react-native-worklets/plugin`: the Babel plugin (section 2). Expo's `babel-preset-expo` adds this entry automatically whenever `react-native-worklets` is installed, so it must exist and export a plugin function even though `device/app` loads our plugin by path. `scripts/check-candidates.mjs` (part of `npm test`) checks it for every candidate.
  - `react-native-worklets/src/mock` (and `lib/module/mock`): Jest mock that mirrors the root exports. Documented for app tests.
  - `react-native-worklets/bundleMode`: Metro config helpers. Only needed for Bundle Mode, which is out of scope for milestone 1.
- **Minimum for Reanimated.** Reanimated 4.8.0 imports only from the package root. Values it uses: `scheduleOnUI`, `RuntimeKind`, `runOnUISync`, `createSerializable`, `isWorkletFunction`, `scheduleOnRN`, `createSynchronizable`, `createShareable`, `UIRuntimeId`, `setSerializableMapping`, `makeShareable`, `createWorkletRuntime`, `executeOnUIRuntimeSync`, `runOnJS`, `runOnRuntime`, `runOnUI`, `hasSerializableMapping`, `toggleSlowAnimationsOnUIRuntime`, `getUIRuntimeHolder`, `getUISchedulerHolder`. Types: `WorkletFunction`, `SerializableRef`, `ShareableHost`, `ShareableGuest`, `MakeShareableClone`, `WorkletRuntime`, `FixedSynchronizable`.

## 2. Babel plugin output (observed)

Observed by running `react-native-worklets@0.14.0/plugin` on sample input with Babel 7, outside Bundle Mode. Our plugin must produce output the **published runtime accepts** (so it can be validated against the baseline) and that **our candidates accept**.

For a worklet like:

```js
const k = 3;
const obj = { a: 1 };
function add(x) {
  'worklet';
  return x + k + obj.a;
}
```

the plugin emits, in place of the function:

```js
const _worklet_<HASH>_init_data = {
  code: "(function add_sampleJs1(x){let[k,obj]=this.__closure;return x+k+obj.a;})",
  location: "/app/src/sample.js",   // dev only
  sourceMap: "{...}",              // dev only, JSON string
};
const add = function add_sampleJs1Factory([_worklet_<HASH>_init_data, k, obj]) {
  const _e = [new global.Error(), -3, -27];          // dev only
  const add = function (x) {
    "use no memo";
    return x + k + obj.a;
  };
  add.__closure = [k, obj];
  add.__workletHash = <HASH>;
  add.__pluginVersion = "0.14.0";                     // dev only
  add.__initData = _worklet_<HASH>_init_data;
  add.__stackDetails = _e;                            // dev only
  return add;
}([_worklet_<HASH>_init_data, k, obj]);
```

Contract, as far as other code can observe it:

| Property | Meaning |
| --- | --- |
| `__closure` | Array of captured outer variables, in the order the `code` string destructures them. |
| `__workletHash` | Number identifying the code. Same code → same hash; different code must not collide in practice. Used as a cache key. |
| `__initData.code` | A standalone function expression as a string. It reads captured variables with `let[...]=this.__closure;` at the top, so the runtime evaluates it and calls it with `this` bound to an object whose `__closure` holds the (deserialized) captures. The function is named `<name>_<fileSlug><counter>`. |
| `__initData.location`, `.sourceMap` | Dev only: source file path and a source map for the code string. |
| `__pluginVersion` | Dev only: must equal the runtime's version or the runtime warns about a mismatch. |
| `__stackDetails` | Dev only: `[Error, lineOffset, columnOffset]` used to map error stacks back to source. |
| `"use no memo"` | Directive added to the in-place function so React Compiler leaves it alone. |

Other observed behaviour:

- The function stays callable on the RN runtime as normal JS (the in-place copy). Only the `code` string is evaluated on other runtimes.
- **Autoworkletization:** callbacks passed to Worklets APIs that require worklets are transformed without a `'worklet'` directive (observed for `scheduleOnUI`). The list of positions comes from the public API: parameters typed `WorkletFunction` in `packages/worklets-api/types`, config keys documented as worklets (e.g. `createWorkletRuntime({ initializer })`), and the Reanimated and Gesture Handler callbacks their docs say run on the UI thread. Build this list from types and docs, not from plugin source.
- **Worklet classes** (deprecated), **file-level `'worklet'`**, **object methods**, **referenced worklets** and **objects aggregating worklets** are described in the docs (`docs-worklets/docs/worklets-plugin/about.mdx`).
- **Options** (`docs-worklets/docs/worklets-plugin/options.mdx`): `bundleMode`, `disableInlineStylesWarning`, `disableSourceMaps`, `extraPlugins`, `extraPresets`, `globals`, `omitNativeOnlyData`, `relativeSourceLocation`, `substituteWebPlatformChecks`, `importForwarding`. Milestone 1 needs `globals`, `relativeSourceLocation`, `disableSourceMaps`, `omitNativeOnlyData`; the rest may warn "unsupported".

### Further observed rules

All established by running the published plugin on probe inputs (scripts recorded in `packages/worklets-babel-plugin/README.md`), implemented in `packages/worklets-babel-plugin`, and checked by `compat/plugin-oracle` (581/581 files of the suites and the Worklets/Reanimated/Gesture Handler sources produce the same worklets and closures, as written and after the React Compiler and CommonJS pre-passes).

- **Captures.** Every identifier bound outside the worklet is captured, including imports. Undeclared identifiers are captured too, except a fixed allowlist of runtime globals (JS built-ins, timers, `console`, `performance`, `fetch`/XHR/WebSocket and friends, `global`, `globalThis`, `_WORKLET`, `eval`, …; the full list is `GLOBALS` in `src/rules.js`) plus the plugin's `globals` option. JSX element names and TypeScript type positions are not captured.
- **Recursion.** A worklet that refers to itself reads itself from `this._recur` (`const f=this._recur;`), which the runtime supplies, instead of capturing itself.
- **Nested worklets.** An inner worklet is transformed first; the outer worklet then captures the inner one's `_worklet_<hash>_init_data` object, so each code string appears once.
- **Directives.** `'worklet'` marks a function (or, at the top of a file, every top-level function, function-valued object member and class). `'no-worklet-closure'` makes a worklet capture nothing. `'limit-init-data-hoisting'` puts the init-data constant at the top of the enclosing function instead of the module. All three are stripped from the output.
- **Placement.** Function declarations become `const` (no hoisting). Object methods become properties holding the factory call; class methods with `'worklet'` become class properties.
- **Autoworkletization** matches by callee name (plain call, `obj.name(...)`, or the CommonJS form `(0, _mod.name)(...)`), not by import source; an aliased import is not matched. Positions: `runOnUI`/`runOnUIAsync`/`runOnUISync`/`scheduleOnUI`/`executeOnUIRuntimeSync` arg 0; `runOnRuntime*`/`scheduleOnRuntime*`/`createWorkletRuntime` arg 1, and `createWorkletRuntime({ initializer })`; `useAnimatedStyle`/`useAnimatedProps`/`useDerivedValue`/`useFrameCallback`/`useAnimatedScrollHandler`/`createAnimatedPropAdapter` arg 0; `useAnimatedReaction` args 0 and 1; `withTiming`/`withSpring` args 2 and 3; `withDecay` arg 1; `withRepeat` arg 3. Every function in an object literal passed to `useAnimatedScrollHandler`, `useHandler` or the Gesture Handler 3 hooks (`usePanGesture`, …). `Gesture.<Type>()…on<Event>(fn)` chains and `<LayoutAnimation>…withCallback(fn)` chains. An identifier argument is followed to the function it names, through its declaration and through later assignments (`let t1; … t1 = () => …`).
- **Worklet classes** (a `__workletClass` field, or any top-level class in a `'worklet'` file) are compiled to ES5; their helpers become worklets (ordered dependencies-first), and a `<Name>__classFactory` worklet rebuilds the class and stores itself on it. Any captured identifier used as `new X()` inside a worklet is captured as `X.X__classFactory` and rebuilt with `const X=X__classFactory();` in the code string, wherever X came from.
- **Code strings** are compact, with TypeScript stripped and these syntax transforms applied (Hermes `eval` lacks some of them): arrow functions, shorthand properties, template literals, optional chaining, nullish coalescing, unicode regex, async generators. JSX is left as is (JSX in worklets only works in Bundle Mode).
- **Hash.** Any stable number unique per code string works; the runtime uses it as a cache key. The published plugin's values are below 2^44; ours are below 2^52 and pass every suite.
- **Dev builds** add `location`, `__pluginVersion` (must equal the runtime's package version, or the runtime warns) and optionally `sourceMap` / `__stackDetails`. Ours emits `location` and `__pluginVersion` only, and the suites, including error-trace tests, pass.

Bundle Mode output was not observed (out of scope).

### What the plugin sees in a real app

The plugin rarely sees code as written. Two transforms that run before it change the shape of every call site, and a plugin that only matches the plain shapes leaves those callbacks as ordinary functions. They then cross to the UI runtime as remote functions and throw `Tried to synchronously call a Remote Function` on the first frame. A production app's Android build hit both.

- **React Compiler.** `babel-preset-expo` (and most React 19 apps) run `babel-plugin-react-compiler` first and put the Worklets plugin last. The compiler moves inline callbacks into memo-cache temporaries: `useAnimatedStyle(() => …)` becomes `let t1; if ($[0] !== x) { t1 = () => …; $[1] = t1; } else { t1 = $[1]; } useAnimatedStyle(t1)`, and object arguments (`useAnimatedScrollHandler({ onScroll })`) are moved the same way.
- **Libraries published as transpiled CommonJS.** Imports are called as `(0, _reactNativeReanimated.useAnimatedStyle)(function () { … })` (seen in `stream-chat-react-native-core`).

`compat/plugin-oracle/oracle.cjs --pre react-compiler` and `--pre commonjs` apply each transform before both plugins; `packages/worklets-babel-plugin/test` runs the real React Compiler on a component.

## 3. Runtime globals other code depends on

Reanimated and app code read these on the runtimes Worklets creates:

| Global | Where | Meaning |
| --- | --- | --- |
| `__RUNTIME_KIND` | every runtime | `RuntimeKind` number of the current runtime. |
| `_WORKLET` | worklet runtimes | `true` on UI and worker runtimes. |
| `_getAnimationTimestamp()` | UI runtime | Current frame timestamp in ms. |
| `__frameTimestamp` | UI runtime | Timestamp of the frame being processed, set while frame callbacks run. |
| `requestAnimationFrame` (+ `cancelAnimationFrame`) | UI runtime | Frame callbacks; Reanimated's mappers and animations depend on it. |
| `requestAnimationFrameFinalizer` | UI runtime | Run a callback after the current frame's rAF callbacks. Read by Reanimated. |
| `console` | worklet runtimes | Logs forwarded to the RN console. |
| `queueMicrotask`, `setTimeout`, `setImmediate`, `setInterval` (+ clears) | UI runtime | Timers on the UI runtime (documented in the run-loop guides). |
| `performance.now()` | worklet runtimes | Exercised by upstream runtime tests. |

Reanimated sets its own globals (`__UI_WORKLET_RUNTIME_HOLDER`, `__UI_SCHEDULER_HOLDER`) from `getUIRuntimeHolder()` / `getUISchedulerHolder()` before installing its native module. Those holder objects must carry native state that the C++ functions in section 4 can read.

Upstream also installs many private globals (`__valueUnpacker`, `_createSerializable*`, `__workletsModuleProxy`, …). These are **not** part of the interface. Upstream tests that read them are excluded from the compatibility gate (`compat/exclusions.json`).

## 4. Native API Reanimated builds against

Reanimated 4.8.0 includes exactly one Worklets header, `<worklets/Compat/StableApi.h>`, and fails to compile unless it defines `WORKLETS_STABLE_API_VERSION` as `"0.12.1"`.

The header declares, in namespace `worklets` (with forward declarations of `facebook::jsi::{Runtime, Value, Object, Function}`, `worklets::WorkletRuntime`, `worklets::UIScheduler`):

- **`class Serializable`**: abstract; `virtual jsi::Value toJSValue(jsi::Runtime&) = 0`; virtual destructor; `explicit Serializable(ValueType)`; `ValueType valueType() const`; `static std::shared_ptr<Serializable> undefined()`; protected `ValueType valueType_`.
- **`enum class Serializable::ValueType : std::uint8_t`**, in this order: `UndefinedType, NullType, BooleanType, NumberType, BigIntType, StringType, ObjectType, ArrayType, MapType, SetType, WorkletType, RemoteFunctionType, HandleType, HostObjectType, HostFunctionType, ArrayBufferType, TurboModuleLikeType, ImportType, SynchronizableType, CustomType, SymbolType, ShareableType, ErrorType, RegExpType`. (`HandleType` is marked removed and `SymbolType` unused, but the enumerators must exist.)
- **Free functions:**
  - `std::shared_ptr<WorkletRuntime> getWorkletRuntimeFromHolder(jsi::Runtime&, const jsi::Object&)`
  - `std::shared_ptr<UIScheduler> getUISchedulerFromHolder(jsi::Runtime&, const jsi::Object&)`
  - `jsi::Runtime& getJSIRuntimeFromWorkletRuntime(const std::shared_ptr<WorkletRuntime>&)`
  - `std::weak_ptr<WorkletRuntime> getWeakRuntimeFromJSIRuntime(jsi::Runtime&)`
  - `void scheduleOnUI(const std::shared_ptr<UIScheduler>&, const std::function<void()>&)`
  - `bool isOnUIThread(const std::shared_ptr<UIScheduler>&)`
  - `std::string JSIValueToStdString(jsi::Runtime&, const jsi::Value&)`
  - `std::shared_ptr<Serializable> extractSerializable(jsi::Runtime&, const jsi::Value&, const std::string& errorMessage)` and an overload taking `Serializable::ValueType expectedType`
  - `void runSyncOnRuntime(const std::shared_ptr<WorkletRuntime>&, const std::shared_ptr<Serializable>& worklet)` with overloads adding one or two `const jsi::Value&` arguments
  - `void runSyncOnRuntime(const std::shared_ptr<WorkletRuntime>&, const jsi::Function& worklet)` with an overload adding one `const jsi::Value&`
  - `using RequestAnimationFrameHostFunction = std::function<void(jsi::Runtime&, const jsi::Value& callback)>;` and `void installRequestAnimationFrame(jsi::Runtime& uiRuntime, const RequestAnimationFrameHostFunction&)`

`WorkletRuntime` and `UIScheduler` are only forward-declared to Reanimated, so their contents are the candidate's choice.

**Build integration** Reanimated expects:

| Platform | Requirement |
| --- | --- |
| iOS | A CocoaPod named **`RNWorklets`** (Reanimated's podspec has `s.dependency "RNWorklets"`) whose public headers are reachable at `$(PODS_ROOT)/Headers/Public/RNWorklets`, containing `worklets/Compat/StableApi.h`. |
| Android | A Gradle project **`:react-native-worklets`** with `externalNativeBuildDebug` / `externalNativeBuildRelease` tasks; a CMake config package **`react-native-worklets`** (via prefab) exporting target **`react-native-worklets::worklets`**; the shared library **`libworklets.so`**. |
| Both | `node_modules/react-native-worklets/package.json` with a `0.14.x` version (checked at build time on both platforms). |

**Other native consumers of Worklets** (outside the contract above, found in apps):

- **`expo-modules-core`** (Expo SDK 57) builds a Worklets integration whenever a `:react-native-worklets` Gradle project exists (`enableWorkletsIntegration = !isTests` in its `android/build.gradle`; iOS has a matching `ios/Worklets/`). It compiles against upstream-internal headers such as `worklets/SharedItems/Synchronizable.h` and `WorkletRuntime`, which are not part of `StableApi.h`, so a clean-room candidate cannot satisfy it; the build fails with `fatal error: 'worklets/SharedItems/Synchronizable.h' file not found`. Expo gates the C++ on `WORKLETS_ENABLED` (set only when Gradle passes `REACT_NATIVE_WORKLETS_DIR`), and its Kotlin side reports an error only when Expo's worklet APIs are called, so an app that doesn't use them can build with the integration disabled. Expo 57 has no switch for that: disabling it means a dependency patch to `expo-modules-core/android/build.gradle`.
- **Reanimated 4.7.x** also expects `StableApi.h` `0.12.1`, and Worklets 0.13.1's 69 exports are a subset of 0.14's 92, so a 0.14 candidate runs under Reanimated 4.7 when packaged with a `0.13.x` version (Reanimated checks the version, not the API).

## 5. Behaviour

Behaviour is defined by the upstream test suites at the pinned tag, run against the candidate on device (Worklets suites: memory, runtimes, run loop, Babel plugin; Reanimated core/animations), minus the documented exclusions in `compat/exclusions.json`. See `device/README.md`.
