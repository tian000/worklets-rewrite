#!/usr/bin/env node
/**
 * Minimal driver for the upstream ReJest runtime suites, written for this
 * repo. It speaks ReJest's WebSocket protocol (types in
 * ReJest/utils/remoteProtocol.ts): the app connects, sends `hello`, we
 * send `start`, the app streams `log` / `suiteFinished` and ends with
 * `done` (or `error`).
 *
 * Usage:
 *   node device/scripts/run-suites.mjs --platform ios|android [--library worklets|reanimated]
 *        [--only "suite a,suite b"] [--full] [--port 8082] [--timeout-min 30]
 *        [--impl baseline] [--no-launch] [--out results/compat-<platform>-<library>-<impl>.json]
 *
 * The app must already be installed (see device/README.md). By default the
 * driver launches it; with --no-launch, start it yourself.
 */
import { execFileSync } from 'node:child_process';
import { createWriteStream, mkdirSync, writeFileSync } from 'node:fs';
import path from 'node:path';
import { parseArgs } from 'node:util';
import { createRequire } from 'node:module';

const APP_DIR = path.resolve(import.meta.dirname, '../app');
const require = createRequire(path.join(APP_DIR, 'package.json'));
const { WebSocketServer } = require('ws');

const IOS_BUNDLE_ID = 'org.reactjs.native.example.BenchApp';
const ANDROID_PACKAGE = 'com.benchapp';

const { values } = parseArgs({
  options: {
    platform: { type: 'string' },
    library: { type: 'string', default: 'worklets' },
    only: { type: 'string' },
    full: { type: 'boolean', default: false },
    port: { type: 'string', default: '8082' },
    'timeout-min': { type: 'string', default: '30' },
    impl: { type: 'string', default: 'baseline' },
    launch: { type: 'boolean', default: true },
    'no-launch': { type: 'boolean', default: false },
    udid: { type: 'string', default: 'booted' },
    serial: { type: 'string' },
    out: { type: 'string' },
  },
});

const platform = values.platform;
if (platform !== 'ios' && platform !== 'android') {
  console.error('--platform ios|android is required');
  process.exit(2);
}
const port = Number(values.port);
const stamp = new Date().toISOString().replace(/[:.]/g, '-');
const out =
  values.out ?? path.resolve(import.meta.dirname, '../../results', `compat-${platform}-${values.library}-${values.impl}-${stamp}.json`);
mkdirSync(path.dirname(out), { recursive: true });
const logFile = out.replace(/\.json$/, '.log');
const log = createWriteStream(logFile);

function adb(...args) {
  const prefix = values.serial ? ['-s', values.serial] : [];
  return execFileSync('adb', [...prefix, ...args], { encoding: 'utf8' });
}

function launch() {
  if (values['no-launch'] || !values.launch) return;
  if (platform === 'ios') {
    try {
      execFileSync('xcrun', ['simctl', 'terminate', values.udid, IOS_BUNDLE_ID], { stdio: 'ignore' });
    } catch {}
    execFileSync('xcrun', ['simctl', 'launch', values.udid, IOS_BUNDLE_ID], { stdio: 'inherit' });
  } else {
    adb('reverse', `tcp:${port}`, `tcp:${port}`);
    adb('shell', 'am', 'force-stop', ANDROID_PACKAGE);
    adb('shell', 'am', 'start', '-n', `${ANDROID_PACKAGE}/.MainActivity`);
  }
}

const startedAt = Date.now();
const suitesDone = [];
let hello = null;

const wss = new WebSocketServer({ port });
console.log(`[driver] listening on ws://0.0.0.0:${port} (${platform}, ${values.library}, impl=${values.impl})`);

const timeout = setTimeout(() => finish({ type: 'error', message: `timed out after ${values['timeout-min']} min` }), Number(values['timeout-min']) * 60_000);

function finish(result) {
  clearTimeout(timeout);
  const report = {
    platform,
    library: values.library,
    impl: values.impl,
    only: values.only?.split(',').map((s) => s.trim()) ?? null,
    full: values.full,
    device: hello ? { platform: hello.platform, platformVersion: hello.platformVersion } : null,
    declaredSuites: hello?.suites ?? [],
    suitesFinished: suitesDone,
    wallMs: Date.now() - startedAt,
    result,
  };
  writeFileSync(out, JSON.stringify(report, null, 2) + '\n');
  log.end();
  if (result.type === 'done') {
    console.log(`[driver] passed ${result.passed}, failed ${result.failed}, skipped ${result.skipped} in ${(result.durationMs / 1000).toFixed(1)} s`);
    for (const f of result.failures ?? []) console.log(`  ✖ ${f.suite} › ${f.name}: ${(f.errors[0] ?? '').split('\n')[0]}`);
  } else {
    console.log(`[driver] ${result.type}: ${result.message ?? ''}`);
  }
  console.log(`[driver] wrote ${path.relative(process.cwd(), out)} and ${path.relative(process.cwd(), logFile)}`);
  wss.close();
  process.exit(result.type === 'done' ? 0 : 1);
}

// A reload drops the connection and reconnects within seconds; a crash never reconnects.
const RECONNECT_GRACE_MS = 30_000;
let disconnectTimer = null;

wss.on('connection', (socket) => {
  if (disconnectTimer) {
    clearTimeout(disconnectTimer);
    disconnectTimer = null;
  }
  socket.on('close', () => {
    disconnectTimer = setTimeout(
      () => finish({ type: 'error', message: `app disconnected and did not reconnect within ${RECONNECT_GRACE_MS / 1000} s (crashed?). Check ~/Library/Logs/DiagnosticReports (iOS) or adb logcat (Android).` }),
      RECONNECT_GRACE_MS
    );
  });
  socket.on('message', (raw) => {
    let msg;
    try {
      msg = JSON.parse(String(raw));
    } catch {
      return;
    }
    switch (msg.type) {
      case 'hello': {
        hello = msg;
        console.log(`[driver] ${msg.library} app on ${msg.platform} ${msg.platformVersion}; ${msg.suites.length} suites declared`);
        const start = { type: 'start', full: values.full };
        if (values.only) start.only = values.only.split(',').map((s) => s.trim());
        socket.send(JSON.stringify(start));
        break;
      }
      case 'log':
        log.write(`[${msg.level}] ${msg.args.join(' ')}\n`);
        break;
      case 'suiteFinished':
        suitesDone.push(msg.name);
        console.log(`[driver] suite finished: ${msg.name}`);
        break;
      case 'reload':
        // Dev-only reload suites: accept and keep waiting for the app to reconnect.
        socket.send(JSON.stringify({ type: 'reloadAccepted' }));
        break;
      case 'done':
      case 'error':
        finish(msg);
        break;
    }
  });
});

launch();
