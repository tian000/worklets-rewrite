'use strict';
/**
 * Behavioural tests: transform a snippet, run it as a CommonJS module, then
 * rebuild each worklet from its code string in a fresh vm context (no access
 * to the module's variables), exactly as a worklet runtime would: evaluate
 * `__initData.code`, call it with `this = { __closure, _recur }`.
 */
const assert = require('node:assert/strict');
const path = require('node:path');
const vm = require('node:vm');
const { test } = require('node:test');
const babel = require('@babel/core');

const PLUGIN = path.resolve(__dirname, '..');
// Test input only (built so the clean-room import check doesn't mistake it for a real import).
const WORKLETS_PKG = ['react-native', 'worklets'].join('-');
const REANIMATED_PKG = ['react-native', 'reanimated'].join('-');

function transform(source, { filename = '/app/src/case.js', env = 'production', options = {} } = {}) {
  process.env.BABEL_ENV = env;
  process.env.NODE_ENV = env;
  const ts = /\.tsx?$/.test(filename);
  return babel.transformSync(source, {
    filename,
    babelrc: false,
    configFile: false,
    presets: ts ? [[require.resolve('@babel/preset-typescript'), { isTSX: filename.endsWith('.tsx'), allExtensions: true }]] : [],
    plugins: [[PLUGIN, options], require.resolve('@babel/plugin-transform-modules-commonjs')],
  }).code;
}

/** Evaluate transformed module code with optional injected modules/globals; return its exports. */
function load(code, globals = {}) {
  const module = { exports: {} };
  const fn = new Function('module', 'exports', 'require', ...Object.keys(globals), code);
  fn(module, module.exports, (id) => globals.__modules?.[id] ?? {}, ...Object.values(globals));
  return module.exports;
}

/** Minimal worklet runtime: rebuild a worklet from its code string in an isolated context. */
function rehydrate(worklet, context = vm.createContext({ console })) {
  assert.equal(typeof worklet.__workletHash, 'number', 'worklet has __workletHash');
  assert.equal(typeof worklet.__initData?.code, 'string', 'worklet has __initData.code');
  const impl = vm.runInContext(worklet.__initData.code, context);
  const closure = (worklet.__closure ?? []).map((v) => (typeof v === 'function' && v.__workletHash ? rehydrate(v, context) : v));
  const self = function (...args) {
    return impl.apply({ __closure: closure, _recur: self }, args);
  };
  return self;
}

test('captures outer variables and runs from the code string alone', () => {
  const m = load(transform(`
    const k = 3; const obj = { a: 1 };
    export function add(x) { 'worklet'; return x + k + obj.a; }
  `));
  assert.equal(m.add(1), 5, 'in-place function still works on the RN side');
  assert.deepEqual(m.add.__closure, [3, { a: 1 }]);
  assert.equal(rehydrate(m.add)(1), 5);
  assert.match(m.add.__initData.code, /let\[k,obj\]=this\.__closure/);
});

test('recursion goes through this._recur', () => {
  const m = load(transform(`export function fact(n) { 'worklet'; return n <= 1 ? 1 : n * fact(n - 1); }`));
  assert.equal(m.fact.__closure, undefined);
  assert.equal(rehydrate(m.fact)(5), 120);
});

test('nested worklets capture the inner init data and work after rehydration', () => {
  const m = load(transform(`
    const k = 10;
    export function outer(a) {
      'worklet';
      function inner(b) { 'worklet'; return b + k; }
      return inner(a) + (inner.__workletHash > 0 ? 1 : 0);
    }
  `));
  assert.equal(rehydrate(m.outer)(1), 12);
});

test('runtime globals are not captured; undeclared names are', () => {
  const m = load(transform(`export function f() { 'worklet'; return [Math.max(1, 2), typeof console, typeof someGlobal]; }`), { someGlobal: 7 });
  assert.deepEqual(m.f.__closure, [7]);
});

test("'no-worklet-closure' captures nothing and is stripped", () => {
  const m = load(transform(`const k = 1; export function f() { 'worklet'; 'no-worklet-closure'; return typeof k; }`));
  assert.equal(m.f.__closure, undefined);
  assert.doesNotMatch(m.f.__initData.code, /no-worklet-closure|'worklet'/);
  assert.equal(rehydrate(m.f)(), 'undefined');
});

test("'limit-init-data-hoisting' keeps init data inside the enclosing function", () => {
  const code = transform(`
    export function outer() { 'worklet'; 'no-worklet-closure';
      const v = 2; const inner = () => { 'worklet'; 'limit-init-data-hoisting'; return v; }; return inner; }
  `);
  const m = load(code);
  const inner = rehydrate(m.outer)();
  assert.equal(rehydrate(inner)(), 2);
});

test('autoworkletization by callee name, argument position, objects, gestures and layout builders', () => {
  const code = transform(`
    import { runOnUI as rou } from '${WORKLETS_PKG}';
    runOnUI(() => 1);
    rou(() => 2);                                   // aliased: not workletized
    runOnRuntime(rt, () => 3);
    withTiming(1, {}, (finished) => finished);
    useAnimatedScrollHandler({ onScroll: (e) => e, onBeginDrag(e) { return e; } });
    createWorkletRuntime({ name: 'x', initializer: () => {} , other: () => {} });
    Gesture.Pan().minDistance(1).onUpdate((e) => e);
    other.onUpdate((e) => e);                       // not a Gesture chain
    FadeIn.duration(100).withCallback((f) => f);
    const handler = () => 4; useAnimatedStyle(handler);
  `);
  assert.equal((code.match(/__workletHash = /g) || []).length, 9);
});

test('autoworkletization follows assignments, as in React Compiler memoized callbacks', () => {
  const code = transform(`
    export function useBox(cache, size) {
      let t1;
      if (cache[0] !== size) { t1 = () => ({ width: size }); cache[0] = size; cache[1] = t1; } else { t1 = cache[1]; }
      let t2;
      if (cache[2] !== size) { t2 = { onScroll: (e) => e.contentOffset.x + size }; cache[2] = size; cache[3] = t2; } else { t2 = cache[3]; }
      useAnimatedScrollHandler(t2);
      return useAnimatedStyle(t1);
    }
  `);
  assert.equal((code.match(/__workletHash = /g) || []).length, 2);
});

test('autoworkletization sees through CommonJS-style `(0, _mod.name)(...)` callees', () => {
  // Libraries published as transpiled CommonJS call imports this way: (0, _mod.useAnimatedStyle)(...).
  const code = transform(`
    var _reanimated = require('x');
    (0, _reanimated.useAnimatedStyle)(function () { return { opacity: 1 }; });
    (0, _reanimated.withTiming)(1, {}, function (finished) { return finished; });
  `);
  assert.equal((code.match(/__workletHash = /g) || []).length, 2);
});

test('worklet classes rebuild on the other runtime, including `new X()` on a captured identifier', () => {
  const m = load(transform(`
    class Counter { __workletClass = true; value = 1; inc() { return ++this.value; } }
    export function use() { 'worklet'; const c = new Counter(); c.inc(); return c.inc(); }
  `));
  assert.equal(m.use(), 3);
  assert.match(m.use.__initData.code, /const Counter=Counter__classFactory\(\)/);
  assert.equal(rehydrate(m.use)(), 3);
});

test('file-level directive workletizes top-level functions, object members and classes', () => {
  const m = load(transform(`'worklet';
    const one = () => 1;
    const box = { two: () => 2 };
    export const three = () => one() + box.two();
    export class K { seven() { return 7; } }
  `));
  assert.equal(m.three(), 3);
  assert.equal(typeof m.three.__workletHash, 'number');
  assert.equal(new m.K().seven(), 7);
});

test('TypeScript types are never captured and generic arrows parse in .ts files', () => {
  const m = load(
    transform(
      `type P = { n: number };
       export const id = <T,>(x: T): T => { 'worklet'; return x; };
       export function f({ n }: P): number { 'worklet'; type L = number; return (n as L) + 1; }`,
      { filename: '/app/src/case.ts' }
    )
  );
  assert.equal(m.f.__closure, undefined);
  assert.equal(rehydrate(m.f)({ n: 1 }), 2);
  assert.equal(rehydrate(m.id)(5), 5);
});

test('async generators are compiled out of code strings', () => {
  const m = load(transform(`export function f() { 'worklet'; async function* gen() { yield 1; } return gen; }`));
  assert.doesNotMatch(m.f.__initData.code, /async function\*/);
});

test('dev builds carry plugin version and location; release builds do not', () => {
  const dev = load(transform(`export function f() { 'worklet'; return 1; }`, { env: 'development', options: { pluginVersion: '9.9.9' } }));
  assert.equal(dev.f.__pluginVersion, '9.9.9');
  assert.equal(dev.f.__initData.location, '/app/src/case.js');
  const rel = load(transform(`export function f() { 'worklet'; return 1; }`));
  assert.equal(rel.f.__pluginVersion, undefined);
  assert.equal(rel.f.__initData.location, undefined);
});

// React Compiler runs before the Worklets plugin in Expo and many RN apps (babel-preset-expo puts
// the Worklets plugin last). It moves inline callbacks into memo-cache temporaries, so a plugin that
// only recognises inline arguments silently leaves them as plain functions; at runtime they become
// remote functions and throw on the UI thread. Run the real compiler first and count worklets.
function transformWithCompiler(source) {
  process.env.BABEL_ENV = 'production';
  process.env.NODE_ENV = 'production';
  return babel.transformSync(source, {
    filename: '/app/src/Component.jsx',
    babelrc: false,
    configFile: false,
    parserOpts: { plugins: ['jsx'] },
    plugins: [[require.resolve('babel-plugin-react-compiler'), {}], PLUGIN],
  }).code;
}

test('React Compiler output: every auto-workletized position in a component is still a worklet', () => {
  const code = transformWithCompiler(`
    import { View } from 'react-native';
    import Animated, { useSharedValue, useAnimatedStyle, useDerivedValue, useAnimatedReaction,
      useAnimatedScrollHandler, withTiming } from '${REANIMATED_PKG}';
    import { Gesture, GestureDetector } from 'react-native-gesture-handler';
    export function Box({ size }) {
      const sv = useSharedValue(0);
      const doubled = useDerivedValue(() => sv.get() * size);                        // 1
      useAnimatedReaction(() => doubled.get(), (v) => sv.set(v + size));            // 2, 3
      const onScroll = useAnimatedScrollHandler({ onScroll: (e) => sv.set(e.contentOffset.y * size) }); // 4
      const style = useAnimatedStyle(() => ({                                       // 5
        width: withTiming(doubled.get() * size, {}, (finished) => finished && size)  // 6
      }));
      const pan = Gesture.Pan().onUpdate((e) => sv.set(e.translationX * size));     // 7
      return <GestureDetector gesture={pan}><Animated.ScrollView onScroll={onScroll}>
        <Animated.View style={style} /></Animated.ScrollView></GestureDetector>;
    }
  `);
  assert.match(code, /\$\[\d+\]/, 'React Compiler memoized the component (otherwise this test proves nothing)');
  assert.equal((code.match(/__workletHash = /g) || []).length, 7);
});

test('React Compiler output: an explicit worklet passed by reference stays a worklet', () => {
  const code = transformWithCompiler(`
    import { useAnimatedStyle, useSharedValue } from '${REANIMATED_PKG}';
    export function useOpacity(target) {
      const sv = useSharedValue(target);
      const updater = () => { 'worklet'; return { opacity: sv.get() * target }; };
      return useAnimatedStyle(updater);
    }
  `);
  assert.equal((code.match(/__workletHash = /g) || []).length, 1);
});
