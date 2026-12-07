# @bench/worklets-babel-plugin

Clean-room Babel plugin that turns worklet functions into the format the `react-native-worklets` 0.14 runtime accepts (`__closure`, `__workletHash`, `__initData`, …). It was written from the public docs and **black-box observation** of the published plugin's output; the published plugin's source was never read. The format and rules are documented in `docs/INTERFACE.md` section 2.

## Use

```js
// babel.config.js
module.exports = {
  presets: ['module:@react-native/babel-preset'],
  plugins: [require.resolve('<repo>/packages/worklets-babel-plugin')],
};
```

`device/app` uses it by default (`WORKLETS_BABEL_PLUGIN=published` switches back to the published plugin). Restart Metro with `--reset-cache` after changing plugin code; Metro doesn't notice plugin source changes.

Options: `globals` (extra names never captured), `relativeSourceLocation`, `pluginVersion` (defaults to the installed `react-native-worklets` version). Bundle Mode options are not implemented.

## Layout

| File | What |
| --- | --- |
| `src/plugin.js` | The transform: marking worklets, closure analysis, code strings, factories, worklet classes. |
| `src/rules.js` | Global allowlist and autoworkletization rules, as observed. |
| `test/plugin.test.cjs` | Behavioural tests: rebuild each worklet from its code string in an isolated `vm` context, like a runtime would. |

## How it is verified

1. `npm test -w @bench/worklets-babel-plugin`: 16 behavioural tests, including the real React Compiler run in front of the plugin.
2. `node compat/plugin-oracle/oracle.cjs [--env development] [--pre react-compiler|commonjs]`: runs both plugins over the upstream suites and the Worklets, Reanimated and Gesture Handler sources and compares worklet counts and closures per file. Currently 581/581 identical in both environments, and with each pre-pass. `--pre` applies a transform real apps run before the Worklets plugin (`docs/INTERFACE.md`, "What the plugin sees in a real app"); run all three modes after changing autoworkletization. The oracle refuses to run when its reference is not a published `react-native-worklets` (for example while `device/app` is switched to a candidate); pass `--published <path>` to point it at an installed copy.
3. Device suites (`device/README.md`): with this plugin and the published runtime, the upstream suites give the baseline counts on both platforms (`compat/BASELINE.md`).

## How the rules were observed

Black-box probes run the published plugin (installed in a scratch folder) on generated inputs and record only its output:

- **Globals:** one worklet referencing ~200 candidate global names; names not in the resulting `__closure` are runtime globals.
- **Autoworkletization:** for every exported function of Worklets, Reanimated and Gesture Handler, a call with an arrow at argument positions 0–3, object-literal arguments with candidate keys, method chains on `Gesture.<Type>()` and layout animation builders, and import aliasing / member-call variants.
- **Format details:** nested worklets, recursion, object and class methods, worklet classes, directives, TypeScript, JSX and async generators, in development and production.

To extend the rules, probe the same way and add a case to the oracle corpus or the tests.
