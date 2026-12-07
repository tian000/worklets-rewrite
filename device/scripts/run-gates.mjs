#!/usr/bin/env node
/**
 * Runs the device regression gates (device/app in `gates` mode,
 * app/runtime-tests.config.json: {"library": "gates"}) and records one JSON line per
 * gate per launch.
 *
 *   node device/scripts/run-gates.mjs --platform android|ios [--serial <id>] [--udid <UDID>]
 *        [--impl baseline] [--launches 2] [--only events,many-worklets]
 *        [--timeout-min 15] [--out results/gates-<platform>-<impl>-<stamp>.jsonl]
 *
 * Every gate runs in its own cold launch (so one gate's garbage or crash cannot leak into
 * another's numbers); `--launches N` repeats the whole set N times.
 *
 * The gates use only the public Worklets/Reanimated API. Memory and per-thread CPU are
 * measured here, from outside the app, so the numbers mean the same for every
 * implementation: at each `sample` point the app pauses while this script reads
 * `dumpsys meminfo` and /proc/<pid>/task/<tid>/stat (Android) or `footprint` (iOS
 * simulator, best effort). A crash during a gate is recorded as a failed gate.
 *
 * Record: {"type":"gate","id":"device/<name>","impl","platform","launch","runId",
 *          "metrics":{...},"absolute":{"ok":bool,"reason"?},"samples":{label:{...}}}
 */
import { execFileSync } from 'node:child_process';
import { appendFileSync, mkdirSync } from 'node:fs';
import { createRequire } from 'node:module';
import path from 'node:path';
import { parseArgs } from 'node:util';

const APP_DIR = path.resolve(import.meta.dirname, '../app');
const { WebSocketServer } = createRequire(path.join(APP_DIR, 'package.json'))('ws');
const IOS_BUNDLE_ID = 'org.reactjs.native.example.BenchApp';
const ANDROID_PACKAGE = 'com.benchapp';
const PORT = 8082;
const CLOCK_TICK_MS = 10; // Android USER_HZ = 100

const { values } = parseArgs({
  options: {
    platform: { type: 'string' },
    udid: { type: 'string', default: 'booted' },
    serial: { type: 'string' },
    impl: { type: 'string', default: 'baseline' },
    launches: { type: 'string', default: '2' },
    only: { type: 'string' },
    'timeout-min': { type: 'string', default: '15' },
    out: { type: 'string' },
  },
});
const platform = values.platform;
if (platform !== 'ios' && platform !== 'android') {
  console.error('--platform ios|android is required');
  process.exit(2);
}
const stamp = new Date().toISOString().replace(/[:.]/g, '-');
const out = path.resolve(values.out ?? path.join(import.meta.dirname, '../../results', `gates-${platform}-${values.impl}-${stamp}.jsonl`));
mkdirSync(path.dirname(out), { recursive: true });

const adb = (...args) => execFileSync('adb', [...(values.serial ? ['-s', values.serial] : []), ...args], { encoding: 'utf8', maxBuffer: 64 << 20 });
const sh = (cmd) => adb('shell', cmd);

function launch() {
  if (platform === 'ios') {
    try {
      execFileSync('xcrun', ['simctl', 'terminate', values.udid, IOS_BUNDLE_ID], { stdio: 'ignore' });
    } catch {}
    execFileSync('xcrun', ['simctl', 'launch', values.udid, IOS_BUNDLE_ID], { stdio: 'ignore' });
  } else {
    adb('reverse', `tcp:${PORT}`, `tcp:${PORT}`);
    try {
      adb('logcat', '-b', 'crash', '-c');
    } catch {}
    adb('shell', 'am', 'start', '-S', '-n', `${ANDROID_PACKAGE}/.MainActivity`);
  }
}

function stop() {
  try {
    if (platform === 'ios') execFileSync('xcrun', ['simctl', 'terminate', values.udid, IOS_BUNDLE_ID], { stdio: 'ignore' });
    else adb('shell', 'am', 'force-stop', ANDROID_PACKAGE);
  } catch {}
}

function appPid() {
  try {
    if (platform === 'ios') return execFileSync('pgrep', ['-f', 'BenchApp.app/BenchApp'], { encoding: 'utf8' }).trim().split('\n')[0] || null;
    return sh(`pidof ${ANDROID_PACKAGE}`).trim().split(/\s+/)[0] || null;
  } catch {
    return null;
  }
}

/** Crash lines for the app since the launch (Android only). */
function crashLog() {
  if (platform !== 'android') return '';
  try {
    const text = adb('logcat', '-b', 'crash', '-d');
    return text
      .split('\n')
      .filter((l) => /Fatal signal|FATAL EXCEPTION|>>> com\.benchapp|#0\d /.test(l))
      .slice(0, 20)
      .join('\n');
  } catch {
    return '';
  }
}

/** CPU ticks per thread group: ui (the main thread), js (mqt_*js), render, total. */
function threadTicks(pid) {
  const text = sh(`for t in /proc/${pid}/task/*; do cat $t/stat 2>/dev/null; echo; done`);
  const groups = { ui: 0, js: 0, render: 0, total: 0 };
  for (const line of text.split('\n')) {
    const m = /^(\d+) \((.*)\) \S+ (.*)$/.exec(line.trim());
    if (!m) continue;
    const fields = m[3].split(' ');
    const ticks = Number(fields[10]) + Number(fields[11]); // utime + stime
    if (!Number.isFinite(ticks)) continue;
    const tid = m[1];
    const name = m[2];
    groups.total += ticks;
    if (tid === String(pid)) groups.ui += ticks;
    else if (/^mqt_(v_)?js$/.test(name)) groups.js += ticks;
    else if (name === 'RenderThread') groups.render += ticks;
  }
  return groups;
}

function memoryAndroid() {
  const text = sh(`dumpsys meminfo ${ANDROID_PACKAGE}`);
  const num = (re) => {
    const m = re.exec(text);
    return m ? Number(m[1]) : null;
  };
  return { pssKb: num(/TOTAL PSS:\s+(\d+)/) ?? num(/^\s*TOTAL\s+(\d+)/m), nativeKb: num(/Native Heap:\s+(\d+)/), javaKb: num(/Java Heap:\s+(\d+)/) };
}

function memoryIos(pid) {
  try {
    const text = execFileSync('footprint', ['-p', pid], { encoding: 'utf8' });
    const m = /phys_footprint:\s+([\d.]+)\s*([KMG])B/i.exec(text) ?? /Footprint:\s+([\d.]+)\s*([KMG])B/i.exec(text);
    if (!m) return { pssKb: null };
    const mult = { K: 1, M: 1024, G: 1024 * 1024 }[m[2].toUpperCase()];
    return { pssKb: Math.round(Number(m[1]) * mult) };
  } catch {
    return { pssKb: null };
  }
}

function cpuMsIos(pid) {
  try {
    const t = execFileSync('ps', ['-o', 'time=', '-p', pid], { encoding: 'utf8' }).trim(); // [[dd-]hh:]mm:ss.ss
    const parts = t.split(':').map(Number);
    const seconds = parts.reduce((acc, p) => acc * 60 + p, 0);
    return { total: Math.round(seconds * 1000) };
  } catch {
    return { total: null };
  }
}

function takeSample() {
  const pid = appPid();
  const at = Date.now();
  if (!pid) return { at, pid: null };
  if (platform === 'android') {
    const t = threadTicks(pid);
    return { at, pid, ...memoryAndroid(), cpuMs: { ui: t.ui * CLOCK_TICK_MS, js: t.js * CLOCK_TICK_MS, render: t.render * CLOCK_TICK_MS, total: t.total * CLOCK_TICK_MS } };
  }
  return { at, pid, ...memoryIos(pid), cpuMs: cpuMsIos(pid) };
}

/** Metrics for one phase (a pair of samples). */
function phaseMetrics(name, a, b) {
  const p = (k) => (name ? `${name}.${k}` : k);
  const m = {};
  if (!a || !b) return m;
  m[p('wallMs')] = b.at - a.at;
  for (const [key, label] of [['ui', 'uiThreadCpuMs'], ['js', 'jsThreadCpuMs'], ['render', 'renderThreadCpuMs'], ['total', 'processCpuMs']]) {
    if (a.cpuMs?.[key] != null && b.cpuMs?.[key] != null) m[p(label)] = b.cpuMs[key] - a.cpuMs[key];
  }
  if (a.pssKb != null && b.pssKb != null) m[p('pssDeltaKb')] = b.pssKb - a.pssKb;
  if (a.nativeKb != null && b.nativeKb != null) m[p('nativeDeltaKb')] = b.nativeKb - a.nativeKb;
  if (b.pssKb != null) m[p('pssKbAtEnd')] = b.pssKb;
  return m;
}

/** Gate-specific names for the generic phase metrics (see device/README.md). */
function aliases(id, metrics) {
  if (id === 'device/many-worklets' && metrics.pssDeltaKb != null && metrics.worklets) metrics.perWorkletKb = metrics.pssDeltaKb / metrics.worklets;
  if (id === 'device/mount-churn' && metrics['late.nativeDeltaKb'] != null) {
    // Native memory per cycle between cycles 10 and 30 (after warm-up): ~0 when memory levels off.
    metrics.nativeKbPerCycleLate = metrics['late.nativeDeltaKb'] / 20;
    metrics.pssKbPerCycleLate = metrics['late.pssDeltaKb'] / 20;
  }
  return metrics;
}

const ALL_GATES = [
  'device/events-during-sync',
  'device/many-worklets',
  'device/mount-churn',
  'device/live-data',
  'device/code-cache-after-gc',
  'device/external-memory-pressure',
  'device/large-data-tick-churn',
  'device/warm-cache-and-roundtrip',
];
// Diagnostics: run only when named with --only.
const DIAG_GATES = ['device/mount-churn-curve'];
const filters = values.only ? values.only.split(',').map((s) => s.trim()) : null;
const gateIds = filters ? [...ALL_GATES, ...DIAG_GATES].filter((id) => filters.some((f) => id === f || id === `device/${f}`) || (!DIAG_GATES.includes(id) && filters.some((f) => id.includes(f)))) : ALL_GATES;
if (gateIds.length === 0) {
  console.error(`--only matched no gate (gates: ${ALL_GATES.join(', ')})`);
  process.exit(2);
}
const plan = [];
for (let l = 1; l <= Number(values.launches); l++) for (const id of gateIds) plan.push({ launch: l, id });
let step = -1;

const wss = new WebSocketServer({ port: PORT });
const launches = Number(values.launches);
let launchIndex = 0;
let records = 0;
let failures = 0;
let timer = null;
let launchDone = false;
let activeSocket = null;

function write(record) {
  appendFileSync(out, JSON.stringify(record) + '\n');
  records += 1;
  if (!record.absolute.ok) failures += 1;
  const keys = Object.entries(record.metrics)
    .filter(([k]) => !k.includes('.') && !k.endsWith('AtEnd'))
    .map(([k, v]) => `${k}=${Math.round(v * 100) / 100}`)
    .join(' ');
  console.log(`[gates]   ${record.id.padEnd(28)} ${record.absolute.ok ? 'ok  ' : 'FAIL'} ${record.absolute.reason ?? ''} ${keys}`);
}

function runOne() {
  step += 1;
  launchIndex = plan[step].launch;
  launchDone = false;
  console.log(`[gates] launch ${launchIndex}/${launches} ${plan[step].id} (${platform}, impl=${values.impl})`);
  clearTimeout(timer);
  timer = setTimeout(() => fail(`launch ${launchIndex} timed out`), Number(values['timeout-min']) * 60_000);
  launch();
}

function next() {
  stop();
  if (step + 1 < plan.length) runOne();
  else {
    clearTimeout(timer);
    console.log(`[gates] ${records} records (${failures} failed) → ${path.relative(process.cwd(), out)}`);
    wss.close();
    process.exit(failures > 0 ? 3 : 0);
  }
}

function fail(message) {
  console.error(`[gates] error: ${message}`);
  stop();
  wss.close();
  process.exit(1);
}

wss.on('connection', (socket) => {
  activeSocket = socket;
  let finished = false; // this connection's launch is over (done, or handled as a crash)
  let hello = null;
  let current = null; // { id, samples }
  const runId = `${stamp}-l${launchIndex}-${step}`;
  const base = () => ({ type: 'gate', impl: values.impl, platform, launch: launchIndex, runId, worklets: hello?.worklets, buildConfiguration: hello?.dev ? 'debug' : 'release' });

  socket.on('message', (raw) => {
    const msg = JSON.parse(String(raw));
    if (msg.type === 'hello') {
      hello = msg;
      if (msg.dev) console.warn('[gates] warning: Debug build; use a Release build for numbers');
      socket.send(JSON.stringify({ type: 'start', only: [plan[step].id] }));
    } else if (msg.type === 'log') {
      console.log(`[gates]   ${msg.text}`);
    } else if (msg.type === 'gate-start') {
      current = { id: msg.id, samples: {} };
    } else if (msg.type === 'sample') {
      if (current) current.samples[msg.label] = takeSample();
      socket.send(JSON.stringify({ type: 'sampled', label: msg.label }));
    } else if (msg.type === 'gate') {
      const metrics = { ...msg.metrics };
      for (const ph of msg.phases ?? []) Object.assign(metrics, phaseMetrics(ph.name, current?.samples[ph.from], current?.samples[ph.to]));
      const crash = crashLog();
      const absolute = crash ? { ok: false, reason: `crash logged: ${crash.split('\n')[0]}` } : msg.absolute;
      write({ ...base(), id: msg.id, metrics: aliases(msg.id, metrics), absolute, samples: current?.samples ?? {} });
      current = null;
    } else if (msg.type === 'error') {
      fail(`${msg.message}\n${msg.stack ?? ''}`);
    } else if (msg.type === 'done') {
      finished = true;
      launchDone = true;
      next();
    }
  });

  socket.on('close', () => {
    // Only the connection of the launch in progress may end it; a previous launch's socket
    // closing late (after force-stop) must not touch the next launch.
    if (finished || socket !== activeSocket) return;
    // The app went away mid-run: record the gate in progress as a crash, then move on.
    setTimeout(() => {
      if (finished || socket !== activeSocket) return;
      finished = true;
      const alive = appPid();
      const crash = crashLog();
      if (current) {
        write({ ...base(), id: current.id, metrics: {}, absolute: { ok: false, reason: `app ${alive ? 'disconnected' : 'died'} during the gate${crash ? `: ${crash.split('\n')[0]}` : ''}` }, samples: current.samples, crashLog: crash });
      }
      launchDone = true;
      next();
    }, 3000);
  });
});

runOne();
