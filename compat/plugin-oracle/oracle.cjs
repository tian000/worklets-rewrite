#!/usr/bin/env node
/**
 * Black-box oracle for packages/worklets-babel-plugin.
 *
 * Runs the published react-native-worklets Babel plugin (from device/app's
 * node_modules, executed only) and our clean-room plugin over a corpus, then
 * compares per file:
 *   - how many worklets were produced, and
 *   - the multiset of closures (captured names, order-insensitive).
 * Names, hashes and formatting are expected to differ and are ignored.
 *
 *   node compat/plugin-oracle/oracle.cjs [--env production|development] [--pre react-compiler,commonjs]
 *     [--published <path to react-native-worklets/plugin>] [--verbose] [dirs...]
 *
 * --pre runs transforms that real apps apply BEFORE the Worklets plugin, then feeds the same output
 * to both plugins:
 *   react-compiler  babel-plugin-react-compiler (babel-preset-expo puts the Worklets plugin after it),
 *                   which moves inline callbacks into memo-cache temporaries (`t1 = () => ...`).
 *   commonjs        @babel/plugin-transform-modules-commonjs, the shape of libraries published as
 *                   transpiled CommonJS: imports are called as `(0, _mod.useAnimatedStyle)(...)`.
 * A plugin that only matches the plain shapes compiles these callbacks as ordinary functions; they
 * become remote functions at runtime and throw on the UI thread. Run all three modes:
 *   oracle.cjs && oracle.cjs --pre react-compiler && oracle.cjs --pre commonjs
 */
'use strict';
const fs = require('fs');
const path = require('path');

const ROOT = path.resolve(__dirname, '../..');
const APP = path.join(ROOT, 'device/app');
const babel = require(require.resolve('@babel/core', { paths: [APP, __dirname] }));
const OURS = path.join(ROOT, 'packages/worklets-babel-plugin');

const args = process.argv.slice(2);
const valueOf = (flag) => (args.includes(flag) ? args[args.indexOf(flag) + 1] : undefined);
const env = valueOf('--env') ?? 'production';
const verbose = args.includes('--verbose');
const pre = (valueOf('--pre') ?? '').split(',').filter(Boolean);
const dirs = args.filter((a, i) => !a.startsWith('--') && !['--env', '--pre', '--published'].includes(args[i - 1]));

// The reference must be the published plugin. device/app is switched between implementations
// (device/scripts/use-impl.mjs), and when it points at a candidate, `react-native-worklets/plugin`
// resolves to our own plugin and every file "matches". Refuse that instead of reporting it.
const PUBLISHED = (() => {
  try {
    return path.resolve(valueOf('--published') ?? require.resolve('react-native-worklets/plugin', { paths: [APP] }));
  } catch {
    return null;
  }
})();
const publishedPkg = (() => {
  if (!PUBLISHED) return null;
  for (let dir = path.dirname(PUBLISHED); dir !== path.dirname(dir); dir = path.dirname(dir)) {
    const file = path.join(dir, 'package.json');
    if (fs.existsSync(file)) {
      const pkg = JSON.parse(fs.readFileSync(file, 'utf8'));
      if (pkg.name === 'react-native-worklets') return { dir, version: pkg.version };
    }
  }
  return null;
})();
const realRoot = fs.realpathSync(ROOT);
if (!publishedPkg || fs.realpathSync(publishedPkg.dir).startsWith(realRoot + path.sep) || /rewrite|skeleton/.test(publishedPkg.version)) {
  console.error(
    `oracle: the reference plugin is not a published react-native-worklets (${PUBLISHED}, version ${publishedPkg?.version ?? '?'}).\n` +
      'device/app is probably switched to a candidate: run `node device/scripts/use-impl.mjs baseline` (and npm install there), ' +
      'or pass --published <path to an installed react-native-worklets/plugin>.'
  );
  process.exit(2);
}
const PRE_PLUGINS = {
  'react-compiler': () => [require.resolve('babel-plugin-react-compiler', { paths: [OURS] }), {}],
  commonjs: () => require.resolve('@babel/plugin-transform-modules-commonjs', { paths: [OURS] }),
};
for (const name of pre) {
  if (!PRE_PLUGINS[name]) {
    console.error(`oracle: unknown --pre transform "${name}" (known: ${Object.keys(PRE_PLUGINS).join(', ')})`);
    process.exit(2);
  }
}
const corpus = dirs.length
  ? dirs.map((d) => path.resolve(d))
  : [
      path.join(ROOT, 'third_party/reanimated/apps/common-app/runtime-tests'),
      path.join(APP, 'node_modules/react-native-worklets/src'),
      path.join(APP, 'node_modules/react-native-reanimated/src'),
      path.join(APP, 'node_modules/react-native-gesture-handler/src'),
    ];

process.env.BABEL_ENV = env;
process.env.NODE_ENV = env;
process.chdir(publishedPkg.dir); // the published plugin resolves its helper transforms from here

function files(dir) {
  return fs.readdirSync(dir, { withFileTypes: true }).flatMap((e) => {
    const full = path.join(dir, e.name);
    if (e.isDirectory()) return e.name === 'node_modules' || e.name === '__tests__' ? [] : files(full);
    return /\.(tsx?|jsx?)$/.test(e.name) && !e.name.endsWith('.d.ts') ? [full] : [];
  });
}

function parserPlugins(filename) {
  const ts = /\.tsx?$/.test(filename);
  return filename.endsWith('.tsx') ? ['typescript', 'jsx'] : ts ? ['typescript'] : ['jsx', 'flow'];
}

/** Apply the --pre transforms; returns null when they fail (the file is then skipped for both plugins). */
function preTransform(filename, source) {
  if (!pre.length) return source;
  try {
    return babel.transformSync(source, {
      filename,
      babelrc: false,
      configFile: false,
      sourceType: 'module',
      parserOpts: { plugins: parserPlugins(filename) },
      // Strip TypeScript first, as an app's preset does; the module transform rejects some TS-only syntax.
      presets: /\.tsx?$/.test(filename)
        ? [[require.resolve('@babel/preset-typescript', { paths: [OURS] }), { isTSX: filename.endsWith('.tsx'), allExtensions: true }]]
        : [],
      plugins: pre.map((name) => PRE_PLUGINS[name]()),
    }).code;
  } catch (e) {
    preFailures.push(`${path.relative(ROOT, filename)}: ${String(e.message).split('\n')[0]}`);
    return null;
  }
}

function run(plugin, filename, source) {
  try {
    const { code } = babel.transformSync(source, {
      filename,
      babelrc: false,
      configFile: false,
      sourceType: 'module',
      parserOpts: { plugins: parserPlugins(filename) },
      plugins: [plugin],
    });
    const count = (code.match(/\.__workletHash = /g) || []).length;
    const closures = [...code.matchAll(/code: "\(?(?:async )?function\*? ?[\w$]*\([^]*?let\[([^\]]*)\]=this\.__closure/g)].map((m) =>
      m[1].split(',').map((s) => s.trim().replace(/__classFactory$/, '').replace(/^_worklet_\d+_init_data$/, '_worklet_init_data')).sort().join(',')
    );
    return { count, closures: closures.sort(), error: null };
  } catch (e) {
    return { count: 0, closures: [], error: String(e.message).split('\n')[0] };
  }
}

const preFailures = [];
let total = 0;
let same = 0;
let worklets = 0;
const diffs = [];
for (const dir of corpus) {
  for (const file of files(dir)) {
    const source = fs.readFileSync(file, 'utf8');
    if (!/worklet|useAnimated|useDerivedValue|runOn|scheduleOn|Gesture|withTiming|withSpring|withDecay|withRepeat|withCallback|createWorkletRuntime|useFrameCallback|useHandler|use\w+Gesture/.test(source)) continue;
    const input = preTransform(file, source);
    if (input === null) continue;
    total += 1;
    const a = run(PUBLISHED, file, input);
    const b = run(OURS, file, input);
    worklets += a.count;
    const equal = !a.error && !b.error && a.count === b.count && a.closures.join('|') === b.closures.join('|');
    if (equal) same += 1;
    else diffs.push({ file: path.relative(ROOT, file), a, b });
  }
}

console.log(`oracle (${env}${pre.length ? `, pre: ${pre.join('+')}` : ''}): ${same}/${total} files identical in worklet count and closures; ${worklets} worklets from the published plugin`);
if (preFailures.length) {
  console.log(`  ${preFailures.length} file(s) skipped: the --pre transforms failed on them${verbose ? '' : ' (--verbose lists them)'}`);
  if (verbose) for (const f of preFailures) console.log(`    ${f}`);
}
for (const d of diffs) {
  console.log(`\n✖ ${d.file}: published ${d.a.count}${d.a.error ? ` (error: ${d.a.error})` : ''}, ours ${d.b.count}${d.b.error ? ` (error: ${d.b.error})` : ''}`);
  if (verbose || d.a.count === d.b.count) {
    const onlyA = d.a.closures.filter((c) => !d.b.closures.includes(c));
    const onlyB = d.b.closures.filter((c) => !d.a.closures.includes(c));
    if (onlyA.length) console.log(`    only published: ${onlyA.slice(0, 5).map((c) => `[${c}]`).join(' ')}`);
    if (onlyB.length) console.log(`    only ours:      ${onlyB.slice(0, 5).map((c) => `[${c}]`).join(' ')}`);
  }
}
process.exit(diffs.length ? 1 : 0);
