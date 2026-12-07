#!/usr/bin/env node
/**
 * Package candidates/frame-core as a standalone `react-native-worklets` directory
 * that can be vendored into an app outside this repo.
 *
 * Usage:
 *   node candidates/frame-core/scripts/vendor.mjs --out /path/to/out [--version 0.14.0-frame-core.0]
 */
import { cpSync, existsSync, mkdirSync, readdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import path from 'node:path';

const PKG_DIR = path.resolve(import.meta.dirname, '..');
const REPO_ROOT = path.resolve(PKG_DIR, '../..');
const PLUGIN_SRC = path.join(REPO_ROOT, 'packages/worklets-babel-plugin');
const API_TYPES_SRC = path.join(REPO_ROOT, 'packages/worklets-api/types');

const args = process.argv.slice(2);
let outDir = '';
let versionOverride = '';
for (let i = 0; i < args.length; i++) {
  if (args[i] === '--out' && args[i + 1]) outDir = path.resolve(args[++i]);
  else if (args[i] === '--version' && args[i + 1]) versionOverride = args[++i];
}
if (!outDir) {
  console.error('usage: vendor.mjs --out <dir> [--version <semver>]');
  process.exit(2);
}

rmSync(outDir, { recursive: true, force: true });
mkdirSync(outDir, { recursive: true });

const skipBuild = (src) => {
  const base = path.basename(src);
  return base !== '.cxx' && base !== 'build' && base !== 'node_modules' && base !== '.DS_Store';
};

for (const entry of ['src', 'js', 'Common', 'apple', 'android', 'RNWorklets.podspec', 'mock.js']) {
  const src = path.join(PKG_DIR, entry);
  if (existsSync(src)) {
    cpSync(src, path.join(outDir, entry), { recursive: true, filter: skipBuild });
  }
}

// Vendor the public type declarations so TypeScript consumers outside this repo resolve all types.
cpSync(API_TYPES_SRC, path.join(outDir, 'types'), { recursive: true, filter: skipBuild });

// Rewrite '@bench/worklets-api' type imports in vendored src/*.ts to '../types'.
for (const file of readdirSync(path.join(outDir, 'src'))) {
  if (!file.endsWith('.ts')) continue;
  const full = path.join(outDir, 'src', file);
  const src = readFileSync(full, 'utf8');
  if (src.includes('@bench/worklets-api')) {
    writeFileSync(full, src.replaceAll("'@bench/worklets-api'", "'../types'"));
  }
}

// Vendor the clean-room Babel plugin into ./babel-plugin/ so plugin.js resolves cleanly outside this repo.
const pluginDest = path.join(outDir, 'babel-plugin');
mkdirSync(pluginDest, { recursive: true });
for (const entry of ['package.json', 'index.js', 'src']) {
  const src = path.join(PLUGIN_SRC, entry);
  if (existsSync(src)) {
    cpSync(src, path.join(pluginDest, entry), { recursive: true, filter: skipBuild });
  }
}
writeFileSync(
  path.join(outDir, 'plugin.js'),
  "// Vendored clean-room react-native-worklets/plugin\nmodule.exports = require('./babel-plugin');\n",
);

// Write standalone package.json
const pkg = JSON.parse(readFileSync(path.join(PKG_DIR, 'package.json'), 'utf8'));
if (versionOverride) pkg.version = versionOverride;
delete pkg.scripts;
delete pkg.private;
pkg.types = 'types/index.d.ts';
pkg.files = ['src', 'js', 'types', 'Common', 'apple', 'android', 'babel-plugin', 'RNWorklets.podspec', 'plugin.js', 'mock.js'];
writeFileSync(path.join(outDir, 'package.json'), JSON.stringify(pkg, null, 2) + '\n');

console.log(`[vendor] packaged react-native-worklets@${pkg.version} → ${outDir}`);
