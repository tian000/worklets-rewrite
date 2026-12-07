#!/usr/bin/env node
/**
 * Switch which Worklets implementation device/app is built with.
 *
 *   node device/scripts/use-impl.mjs baseline          # published react-native-worklets@0.14.0
 *   node device/scripts/use-impl.mjs <candidate-name>  # candidates/<candidate-name> (package named react-native-worklets)
 *
 * Rewrites the app's `react-native-worklets` dependency, reinstalls JS
 * dependencies and CocoaPods. Afterwards: restart Metro with --reset-cache
 * and rebuild the native apps (iOS xcodebuild, Android gradlew), because
 * the native code changes with the implementation.
 */
import { execFileSync } from 'node:child_process';
import { existsSync, readFileSync, writeFileSync } from 'node:fs';
import path from 'node:path';

const APP = path.resolve(import.meta.dirname, '../app');
const BASELINE_VERSION = '0.14.0';
const impl = process.argv[2];
if (!impl) {
  console.error('usage: use-impl.mjs baseline|<candidate-name>');
  process.exit(2);
}

let spec;
if (impl === 'baseline') {
  spec = BASELINE_VERSION;
} else {
  const dir = path.resolve(import.meta.dirname, '../../candidates', impl);
  const pkgFile = path.join(dir, 'package.json');
  if (!existsSync(pkgFile)) throw new Error(`no candidate package at ${pkgFile}`);
  const pkg = JSON.parse(readFileSync(pkgFile, 'utf8'));
  if (pkg.name !== 'react-native-worklets') throw new Error(`${pkgFile} must be named "react-native-worklets" to be a drop-in replacement`);
  spec = `file:${path.relative(APP, dir)}`;
}

const appPkgFile = path.join(APP, 'package.json');
const appPkg = JSON.parse(readFileSync(appPkgFile, 'utf8'));
appPkg.dependencies['react-native-worklets'] = spec;
writeFileSync(appPkgFile, JSON.stringify(appPkg, null, 2) + '\n');
console.log(`[use-impl] react-native-worklets → ${spec}`);

const run = (cmd, args, cwd, env = {}) => execFileSync(cmd, args, { cwd, stdio: 'inherit', env: { ...process.env, ...env } });
run('npm', ['install', '--no-audit', '--no-fund'], APP);
run('pod', ['install'], path.join(APP, 'ios'), { LANG: 'en_US.UTF-8', LC_ALL: 'en_US.UTF-8' });
const installed = JSON.parse(readFileSync(path.join(APP, 'node_modules/react-native-worklets/package.json'), 'utf8')).version;
console.log(`[use-impl] installed react-native-worklets ${installed}. Now restart Metro with --reset-cache and rebuild both native apps.`);
