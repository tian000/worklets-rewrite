#!/usr/bin/env node
/**
 * Package-shape checks for every drop-in candidate (`candidates/<name>/package.json` named
 * `react-native-worklets`), the parts an app outside this repo depends on but the device app
 * doesn't exercise:
 *
 * 1. `react-native-worklets/plugin` resolves to a Babel plugin function, and that plugin turns a
 *    'worklet' function into a worklet. Expo's babel-preset-expo adds this entry automatically
 *    whenever react-native-worklets is installed; device/app/babel.config.js names our plugin by
 *    path instead, so a missing or broken entry only shows up in a real app (docs/INTERFACE.md §1).
 * 2. If the candidate has `scripts/vendor.mjs` (packages it as a standalone dependency for another
 *    app), the packaged output passes check 1 too. This catches, e.g., a packaged `plugin.js`
 *    whose require('./plugin') resolves to itself and exports `{}`, compiling no worklets.
 *
 * Exit code 1 with a list of failures; 0 when every candidate passes.
 */
import { execFileSync } from 'node:child_process';
import { existsSync, readdirSync, readFileSync, rmSync, statSync } from 'node:fs';
import { createRequire } from 'node:module';
import path from 'node:path';

const ROOT = path.resolve(import.meta.dirname, '..');
const require = createRequire(import.meta.url);

const failures = [];

function isNativeCandidate(pkgDir) {
  return (
    existsSync(path.join(pkgDir, 'android')) ||
    existsSync(path.join(pkgDir, 'RNWorklets.podspec')) ||
    existsSync(path.join(pkgDir, 'Common'))
  );
}

/** Find TurboModule spec files (Native*.ts / Native*.js) in common package dirs. */
function findTurboModuleSpecs(pkgDir) {
  const found = [];
  for (const relDir of ['js', 'src']) {
    const abs = path.join(pkgDir, relDir);
    if (!existsSync(abs) || !statSync(abs).isDirectory()) continue;
    for (const entry of readdirSync(abs)) {
      if (/^Native[A-Za-z0-9_]*\.(ts|tsx|js)$/.test(entry)) {
        found.push({ dir: relDir, file: path.join(relDir, entry) });
      }
    }
  }
  return found;
}

/** Verify React Native codegenConfig for C++/native drop-in packages. */
function checkCodegenConfig(pkgDir, pkg, label) {
  const cfg = pkg.codegenConfig;
  if (!cfg || typeof cfg !== 'object') {
    failures.push(`${label}: missing codegenConfig in package.json (required by React Native autolinking/Codegen for native modules)`);
    return;
  }
  if (typeof cfg.name !== 'string' || !cfg.name.trim()) {
    failures.push(`${label}: codegenConfig.name must be a non-empty string`);
  }
  if (cfg.type !== 'modules' && cfg.type !== 'all') {
    failures.push(`${label}: codegenConfig.type must be "modules" or "all" (got ${JSON.stringify(cfg.type)})`);
  }
  if (typeof cfg.jsSrcsDir !== 'string' || !cfg.jsSrcsDir.trim()) {
    failures.push(`${label}: codegenConfig.jsSrcsDir must be a non-empty directory path`);
    return;
  }
  const normalizedSrcDir = cfg.jsSrcsDir.replace(/^\.\//, '').replace(/\/+$/, '');
  const absSrcDir = path.join(pkgDir, normalizedSrcDir);
  if (!existsSync(absSrcDir) || !statSync(absSrcDir).isDirectory()) {
    failures.push(`${label}: codegenConfig.jsSrcsDir "${cfg.jsSrcsDir}" does not exist as a directory`);
  }
  if (cfg.android !== undefined) {
    if (typeof cfg.android !== 'object' || !cfg.android || (cfg.android.javaPackageName !== undefined && (typeof cfg.android.javaPackageName !== 'string' || !cfg.android.javaPackageName.trim()))) {
      failures.push(`${label}: codegenConfig.android.javaPackageName must be a non-empty string when specified`);
    }
  }
  // If a TurboModule spec file (e.g. js/NativeWorkletsModule.ts) exists in the package,
  // codegenConfig.jsSrcsDir must cover its directory so Codegen generates the native spec.
  const specs = findTurboModuleSpecs(pkgDir);
  for (const spec of specs) {
    if (normalizedSrcDir !== spec.dir && !spec.dir.startsWith(`${normalizedSrcDir}/`)) {
      failures.push(`${label}: TurboModule spec "${spec.file}" is outside codegenConfig.jsSrcsDir "${cfg.jsSrcsDir}"`);
    }
  }
  // If package.json restricts published files, ensure jsSrcsDir and plugin.js are included.
  if (Array.isArray(pkg.files)) {
    const topDir = normalizedSrcDir.split('/')[0];
    const hasDir = pkg.files.some((f) => {
      const clean = String(f).replace(/^\.\//, '').replace(/\/+$/, '');
      return clean === topDir || clean === normalizedSrcDir || clean === `${topDir}/*` || clean === `${topDir}/**`;
    });
    if (!hasDir) {
      failures.push(`${label}: package.json "files" does not include codegenConfig.jsSrcsDir "${cfg.jsSrcsDir}"`);
    }
    const hasPlugin = pkg.files.some((f) => String(f).replace(/^\.\//, '') === 'plugin.js');
    if (!hasPlugin) {
      failures.push(`${label}: package.json "files" does not include "plugin.js"`);
    }
  }
}

/** Load `<pkgDir>/plugin` in a fresh process (no module cache shared with other candidates) and compile a worklet. */
function checkPluginEntry(pkgDir, label) {
  const entry = path.join(pkgDir, 'plugin.js');
  if (!existsSync(entry)) {
    failures.push(`${label}: no plugin.js (react-native-worklets/plugin is part of the interface, docs/INTERFACE.md §1)`);
    return;
  }
  const probe = `
    const babel = require(${JSON.stringify(require.resolve('@babel/core', { paths: [path.join(ROOT, 'packages/worklets-babel-plugin')] }))});
    const plugin = require(${JSON.stringify(entry)});
    if (typeof plugin !== 'function') { console.log('NOT_A_FUNCTION ' + typeof plugin); process.exit(0); }
    const { code } = babel.transformSync("export function f(x) { 'worklet'; return x + 1; }", {
      filename: '/probe.js', babelrc: false, configFile: false, plugins: [plugin],
    });
    console.log(/__workletHash/.test(code) ? 'OK' : 'NO_WORKLET');
  `;
  let out;
  try {
    out = execFileSync(process.execPath, ['-e', probe], { cwd: pkgDir, encoding: 'utf8', stdio: ['ignore', 'pipe', 'pipe'] }).trim();
  } catch (e) {
    failures.push(`${label}: loading plugin.js failed: ${String(e.stderr || e.message).trim().split('\n').slice(-1)[0]}`);
    return;
  }
  if (out.startsWith('NOT_A_FUNCTION')) failures.push(`${label}: plugin.js exports ${out.split(' ')[1]}, not a Babel plugin function`);
  else if (out !== 'OK') failures.push(`${label}: plugin.js loads but did not compile a 'worklet' function`);
}

let checked = 0;
for (const name of readdirSync(path.join(ROOT, 'candidates'))) {
  const dir = path.join(ROOT, 'candidates', name);
  const pkgFile = path.join(dir, 'package.json');
  if (!existsSync(pkgFile)) continue;
  const pkg = JSON.parse(readFileSync(pkgFile, 'utf8'));
  if (pkg.name !== 'react-native-worklets') continue;
  checked += 1;
  checkPluginEntry(dir, `candidates/${name}`);
  if (isNativeCandidate(dir)) {
    checkCodegenConfig(dir, pkg, `candidates/${name}`);
  }

  const vendor = path.join(dir, 'scripts/vendor.mjs');
  if (existsSync(vendor)) {
    // Inside the repo so the packaged plugin's dependencies resolve from the root node_modules.
    const out = path.join(dir, 'build/vendor-check');
    try {
      execFileSync(process.execPath, [vendor, '--out', out], { cwd: ROOT, stdio: ['ignore', 'ignore', 'pipe'] });
      checkPluginEntry(out, `candidates/${name} (vendored by scripts/vendor.mjs)`);
      const vendoredPkgFile = path.join(out, 'package.json');
      if (existsSync(vendoredPkgFile) && isNativeCandidate(out)) {
        const vendoredPkg = JSON.parse(readFileSync(vendoredPkgFile, 'utf8'));
        checkCodegenConfig(out, vendoredPkg, `candidates/${name} (vendored by scripts/vendor.mjs)`);
      }
    } catch (e) {
      failures.push(`candidates/${name}: scripts/vendor.mjs failed: ${String(e.stderr || e.message).trim().split('\n').slice(-1)[0]}`);
    } finally {
      rmSync(out, { recursive: true, force: true });
    }
  }
}

if (failures.length) {
  console.error(`candidate package check: ${failures.length} failure(s)`);
  for (const f of failures) console.error(`  ✖ ${f}`);
  process.exit(1);
}
console.log(`candidate package check passed (${checked} candidate${checked === 1 ? '' : 's'})`);
