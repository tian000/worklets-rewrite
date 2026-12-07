#!/usr/bin/env node
/**
 * Collects device benchmark records from device/app in `bench` mode
 * (app/runtime-tests.config.json: {"library": "bench"}).
 *
 * Single-implementation mode (app already installed):
 *   node device/scripts/run-bench.mjs --platform ios|android [--udid <UDID>] [--serial <id>]
 *        [--target simulator|emulator|device] [--impl baseline] [--launches 1]
 *        [--samples 200] [--warmup 50] [--only a,b] [--out results/bench-<platform>-<impl>.jsonl]
 *
 * Interleaved AB/BA mode (alternates baseline->candidate and candidate->baseline installs,
 * discarding launch 1 per install so thermal throttling and VSync drift cancel out):
 *   node device/scripts/run-bench.mjs --platform ios|android --interleaved
 *        --baseline-app <path.apk|.app> --candidate-app <path.apk|.app>
 *        [--baseline-impl baseline] [--candidate-impl <name>] [--rounds 2] [--launches 2]
 *        [--samples 200] [--warmup 50] [--only a,b] [--out results/bench-interleaved.jsonl]
 *
 * Writes the same JSONL schema as the host runner (docs/RESULT-SCHEMA.md), so
 * `npm run compare` works on the output.
 */
import { execFileSync } from 'node:child_process';
import { appendFileSync, existsSync, mkdirSync } from 'node:fs';
import { createRequire } from 'node:module';
import path from 'node:path';
import { parseArgs } from 'node:util';

const APP_DIR = path.resolve(import.meta.dirname, '../app');
const IOS_BUNDLE_ID = 'org.reactjs.native.example.BenchApp';
const ANDROID_PACKAGE = 'com.benchapp';
const PORT = 8082;

function usage() {
  console.log(`Usage:
  Single-impl mode (existing behavior):
    node device/scripts/run-bench.mjs --platform ios|android [options]

  Interleaved AB/BA mode (cancels thermal throttling & VSync drift):
    node device/scripts/run-bench.mjs --platform ios|android --interleaved \\
      --baseline-app <apk|app> --candidate-app <apk|app> [options]

Options:
  --platform <ios|android>   Target platform (required)
  --udid <UDID>              iOS simulator UDID (default: booted)
  --serial <id>              Android adb serial
  --target <kind>            simulator | emulator | device
  --impl <name>              Backend label in single-impl mode (default: baseline)
  --launches <n>             Launches per run (single-impl default: 1; interleaved:
                             measured launches per install after 1 discarded warmup launch)
  --samples <n>              Samples per workload (default: 200)
  --warmup <n>               Warmup samples per workload (default: 50)
  --only <a,b>               Comma-separated workload id substrings
  --timeout-min <n>          Per-launch timeout in minutes (default: 20)
  --out <path>               Output JSONL path
  --interleaved              Alternate AB (baseline->candidate) and BA (candidate->baseline)
                             installs across --rounds, discarding launch 1 per install
  --baseline-app <path>      Prebuilt baseline .apk (android) or .app (ios) for --interleaved
  --candidate-app <path>     Prebuilt candidate .apk (android) or .app (ios) for --interleaved
  --baseline-impl <name>     Baseline label for --interleaved (default: baseline)
  --candidate-impl <name>    Candidate label for --interleaved (default: --impl or candidate)
  --rounds <n>               Number of AB/BA rounds for --interleaved (default: 2)
  -h, --help                 Show this help message`);
}

const { values } = parseArgs({
  options: {
    help: { type: 'boolean', short: 'h', default: false },
    platform: { type: 'string' },
    udid: { type: 'string', default: 'booted' },
    serial: { type: 'string' },
    target: { type: 'string' },
    impl: { type: 'string', default: 'baseline' },
    launches: { type: 'string' },
    samples: { type: 'string', default: '200' },
    warmup: { type: 'string', default: '50' },
    only: { type: 'string' },
    'timeout-min': { type: 'string', default: '20' },
    out: { type: 'string' },
    interleaved: { type: 'boolean', default: false },
    'baseline-app': { type: 'string' },
    'candidate-app': { type: 'string' },
    'baseline-impl': { type: 'string', default: 'baseline' },
    'candidate-impl': { type: 'string' },
    rounds: { type: 'string', default: '2' },
  },
});

if (values.help) {
  usage();
  process.exit(0);
}

const platform = values.platform;
if (platform !== 'ios' && platform !== 'android') {
  console.error('--platform ios|android is required (use --help for usage)');
  process.exit(2);
}

const interleaved = values.interleaved;
const baselineImpl = values['baseline-impl'];
const candidateImpl = values['candidate-impl'] ?? (values.impl !== 'baseline' ? values.impl : 'candidate');
const rounds = Number(values.rounds);
const launches = Number(values.launches ?? (interleaved ? '2' : '1'));
if (!Number.isInteger(launches) || launches < 1) {
  console.error('--launches must be a positive integer');
  process.exit(2);
}

let baselineApp = null;
let candidateApp = null;
if (interleaved) {
  if (!values['baseline-app'] || !values['candidate-app']) {
    console.error('--interleaved requires both --baseline-app and --candidate-app');
    process.exit(2);
  }
  baselineApp = path.resolve(values['baseline-app']);
  candidateApp = path.resolve(values['candidate-app']);
  if (!existsSync(baselineApp)) {
    console.error(`--baseline-app not found: ${baselineApp}`);
    process.exit(2);
  }
  if (!existsSync(candidateApp)) {
    console.error(`--candidate-app not found: ${candidateApp}`);
    process.exit(2);
  }
  if (!Number.isInteger(rounds) || rounds < 1) {
    console.error('--rounds must be a positive integer');
    process.exit(2);
  }
}

const target = values.target ?? (platform === 'ios' ? 'simulator' : 'emulator');
const stamp = new Date().toISOString().replace(/[:.]/g, '-');
const defaultName = interleaved
  ? `bench-${platform}-interleaved-${baselineImpl}-vs-${candidateImpl}-${stamp}.jsonl`
  : `bench-${platform}-${values.impl}-${stamp}.jsonl`;
const out = path.resolve(values.out ?? path.join(import.meta.dirname, '../../results', defaultName));
mkdirSync(path.dirname(out), { recursive: true });

const adb = (...args) => execFileSync('adb', [...(values.serial ? ['-s', values.serial] : []), ...args], { encoding: 'utf8' });

function installApp(appPath) {
  stop();
  if (platform === 'ios') {
    execFileSync('xcrun', ['simctl', 'install', values.udid, appPath], { stdio: 'inherit' });
  } else {
    adb('install', '-r', appPath);
  }
}

function launch() {
  if (platform === 'ios') {
    try {
      execFileSync('xcrun', ['simctl', 'terminate', values.udid, IOS_BUNDLE_ID], { stdio: 'ignore' });
    } catch {}
    execFileSync('xcrun', ['simctl', 'launch', values.udid, IOS_BUNDLE_ID], { stdio: 'ignore' });
  } else {
    adb('reverse', `tcp:${PORT}`, `tcp:${PORT}`);
    adb('shell', 'am', 'start', '-S', '-n', `${ANDROID_PACKAGE}/.MainActivity`);
  }
}

function stop() {
  try {
    if (platform === 'ios') execFileSync('xcrun', ['simctl', 'terminate', values.udid, IOS_BUNDLE_ID], { stdio: 'ignore' });
    else adb('shell', 'am', 'force-stop', ANDROID_PACKAGE);
  } catch {}
}

/**
 * Build the flat schedule of launches.
 * - Standard mode: `launches` recorded launches of `values.impl`, no install step.
 * - Interleaved mode: `rounds` alternating AB / BA pairs. Each leg installs its app,
 *   runs 1 discarded warmup launch (launch 1 per install), then `launches` recorded launches.
 */
function buildSchedule() {
  if (!interleaved) {
    return Array.from({ length: launches }, (_, i) => ({
      impl: values.impl,
      installAppPath: null,
      discard: false,
      runId: `${stamp}-l${i + 1}`,
      label: `launch ${i + 1}/${launches} (${platform} ${target}, impl=${values.impl})`,
    }));
  }
  const steps = [];
  for (let round = 1; round <= rounds; round++) {
    const order = round % 2 === 1 ? 'AB' : 'BA';
    const legs =
      order === 'AB'
        ? [
            { impl: baselineImpl, app: baselineApp },
            { impl: candidateImpl, app: candidateApp },
          ]
        : [
            { impl: candidateImpl, app: candidateApp },
            { impl: baselineImpl, app: baselineApp },
          ];
    for (const leg of legs) {
      const totalPerInstall = launches + 1;
      for (let k = 1; k <= totalPerInstall; k++) {
        const discard = k === 1;
        steps.push({
          impl: leg.impl,
          installAppPath: k === 1 ? leg.app : null,
          discard,
          runId: `${stamp}-r${round}-${order}-${leg.impl}-l${k - 1}`,
          label: `round ${round}/${rounds} (${order}) ${leg.impl} install-launch ${k}/${totalPerInstall}${discard ? ' [discarded warmup]' : ` [recorded ${k - 1}/${launches}]`}`,
        });
      }
    }
  }
  return steps;
}

const schedule = buildSchedule();
const { WebSocketServer } = createRequire(path.join(APP_DIR, 'package.json'))('ws');
const wss = new WebSocketServer({ port: PORT });
let stepIndex = -1;
let records = 0;
let timer = null;

function runNext() {
  stepIndex += 1;
  const step = schedule[stepIndex];
  if (step.installAppPath) {
    console.log(`[bench] installing ${step.impl}: ${step.installAppPath}`);
    installApp(step.installAppPath);
  }
  console.log(`[bench] ${step.label}`);
  clearTimeout(timer);
  timer = setTimeout(() => fail(`${step.label} timed out`), Number(values['timeout-min']) * 60_000);
  launch();
}

function fail(message) {
  console.error(`[bench] error: ${message}`);
  stop();
  wss.close();
  process.exit(1);
}

wss.on('connection', (socket) => {
  let hello = null;
  const step = schedule[stepIndex];
  socket.on('message', (raw) => {
    const msg = JSON.parse(String(raw));
    if (msg.type === 'hello') {
      hello = msg;
      const start = { type: 'start', samples: Number(values.samples), warmup: Number(values.warmup) };
      if (values.only) start.only = values.only.split(',').map((s) => s.trim());
      socket.send(JSON.stringify(start));
    } else if (msg.type === 'log') {
      console.log(`[bench]   ${msg.text}`);
    } else if (msg.type === 'record') {
      const r = msg.record;
      const summary = r.msPerOp ? `median ${(r.msPerOp.median * 1000).toFixed(1)} µs/op` : JSON.stringify(r.metrics);
      if (step.discard) {
        console.log(`[bench]   (discarded) ${r.workload.id.padEnd(36)} ${summary}`);
        return;
      }
      const record = {
        type: 'worklets-rewrite-bench',
        schemaVersion: 1,
        runId: step.runId,
        timestamp: new Date().toISOString(),
        backend: { name: step.impl, version: hello.worklets },
        environment: {
          engine: 'hermes',
          engineVersion: hello.hermes,
          platform: hello.platform,
          arch: platform === 'android' ? 'arm64-v8a' : 'arm64',
          cpu: `${hello.platform} ${hello.platformVersion}`,
          target,
          buildConfiguration: hello.dev ? 'debug' : 'release',
        },
        ...msg.record,
      };
      appendFileSync(out, JSON.stringify(record) + '\n');
      records += 1;
      console.log(`[bench]   ${r.workload.id.padEnd(36)} ${summary}`);
    } else if (msg.type === 'error') {
      fail(`${msg.message}\n${msg.stack ?? ''}`);
    } else if (msg.type === 'done') {
      stop();
      if (stepIndex + 1 < schedule.length) runNext();
      else {
        clearTimeout(timer);
        console.log(`[bench] ${records} records → ${path.relative(process.cwd(), out)}`);
        if (interleaved) {
          console.log(`[bench] compare: npm run compare -- --baseline ${baselineImpl} ${path.relative(process.cwd(), out)}`);
        }
        wss.close();
        process.exit(0);
      }
    }
  });
});

runNext();
