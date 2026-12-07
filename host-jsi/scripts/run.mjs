#!/usr/bin/env node
/**
 * Build the JS bundle and run host-jsi-bench, writing results in the shared
 * JSONL schema (docs/RESULT-SCHEMA.md).
 *
 *   node host-jsi/scripts/run.mjs [--preset release|asan|tsan] [--launches 3]
 *        [--samples 200] [--warmup 50] [--only a,b] [--out results/hostjsi-<core>-<preset>.jsonl]
 *   node host-jsi/scripts/run.mjs --gates [--preset release] [--build-dir host-jsi/build/<dir>] [--only a,b]
 *        [--out results/gates-desktop-<core>.jsonl]   (regression gates, docs/GATES.md)
 *
 * The binary must be built first: cmake --preset <p> && cmake --build --preset <p>
 * (configure with -DBENCH_CORE=<dir> to link a candidate core).
 */
import { spawnSync } from 'node:child_process';
import { appendFileSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { parseArgs } from 'node:util';
import ts from 'typescript';

const HERE = path.resolve(import.meta.dirname, '..');
const ROOT = path.resolve(HERE, '..');
const { values } = parseArgs({
  options: {
    preset: { type: 'string', default: 'release' },
    launches: { type: 'string', default: '1' },
    samples: { type: 'string', default: '200' },
    warmup: { type: 'string', default: '50' },
    only: { type: 'string' },
    out: { type: 'string' },
    'timeout-s': { type: 'string', default: '900' },
    gates: { type: 'boolean', default: false },
    'build-dir': { type: 'string' },
    'gate-args': { type: 'string' },
  },
});

/** Bundle: shared TS modules (transpiled to CommonJS) + driver, with a tiny module registry. */
function buildBundle() {
  const modules = {
    payloads: path.join(ROOT, 'src/workloads/payloads.ts'),
    stats: path.join(ROOT, 'src/harness/stats.ts'),
  };
  const parts = ['var __modules = {}, __cache = {};', 'function require(name) { if (!__cache[name]) { var m = { exports: {} }; __cache[name] = m; __modules[name](m, m.exports); } return __cache[name].exports; }'];
  for (const [name, file] of Object.entries(modules)) {
    const js = ts.transpileModule(readFileSync(file, 'utf8'), { compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2019 } }).outputText;
    parts.push(`__modules[${JSON.stringify(name)}] = function (module, exports) {\n${js}\n};`);
  }
  parts.push(readFileSync(path.join(HERE, values.gates ? 'js/gates.js' : 'js/driver.js'), 'utf8'));
  const out = path.join(HERE, values.gates ? 'build/gates-bundle.js' : 'build/bundle.js');
  mkdirSync(path.dirname(out), { recursive: true });
  writeFileSync(out, parts.join('\n'));
  return out;
}

const bundle = buildBundle();
const binary = values['build-dir'] ? path.resolve(values['build-dir'], 'host-jsi-bench') : path.join(HERE, 'build', values.preset, 'host-jsi-bench');
const args = values.gates
  ? {
      only: values.only ? values.only.split(',') : null,
      // Sanitizer builds: memory checks record only (pass --gate-args '{"sanitizer":true}' with --build-dir).
      sanitizer: values.preset === 'asan' || values.preset === 'tsan',
      ...(values['gate-args'] ? JSON.parse(values['gate-args']) : {}),
    }
  : { samples: Number(values.samples), warmup: Number(values.warmup), only: values.only ? values.only.split(',') : null };
const stamp = new Date().toISOString().replace(/[:.]/g, '-');
let outFile = values.out;
let failed = false;

for (let launch = 1; launch <= Number(values.launches); launch++) {
  const res = spawnSync(binary, ['--bundle', bundle, '--args', JSON.stringify(args), '--timeout-s', values['timeout-s'], ...(values.gates ? ['--detect-concurrency'] : [])], {
    encoding: 'utf8',
    maxBuffer: 1 << 28,
    env: { ...process.env, TSAN_OPTIONS: process.env.TSAN_OPTIONS ?? 'halt_on_error=0 second_deadlock_stack=1' },
  });
  if (res.error) throw res.error;
  const lines = res.stdout.split('\n').filter((l) => l.startsWith('{'));
  const stats = JSON.parse(lines.find((l) => l.includes('"type":"stats"')) ?? '{}');
  const core = stats.core ?? 'unknown';
  outFile ??= path.join(ROOT, 'results', values.gates ? `gates-desktop-${core}-${stamp}.jsonl` : `hostjsi-${core}-${values.preset}-${stamp}.jsonl`);
  mkdirSync(path.dirname(outFile), { recursive: true });
  let records = 0;
  for (const line of lines) {
    const body = JSON.parse(line);
    if (body.type === 'stats') continue;
    if (body.type === 'gate') {
      appendFileSync(outFile, JSON.stringify({ ...body, impl: core, platform: 'desktop', launch, preset: values.preset, timestamp: new Date().toISOString() }) + '\n');
      records++;
      console.log(`[gates] ${body.absolute.ok ? 'pass' : 'FAIL'} ${body.id.padEnd(36)} ${JSON.stringify(body.metrics)}${body.absolute.ok ? '' : `\n        ${body.absolute.reason}`}`);
      if (!body.absolute.ok) failed = true;
      continue;
    }
    const record = {
      type: 'worklets-rewrite-bench',
      schemaVersion: 1,
      runId: `${stamp}-l${launch}`,
      timestamp: new Date().toISOString(),
      backend: { name: core, version: '0' },
      environment: { engine: 'hermes', engineVersion: 'prebuilt macOS hermesvm (device/app pods)', platform: process.platform, arch: process.arch, cpu: os.cpus()[0]?.model ?? 'unknown', target: 'host', buildConfiguration: values.preset },
      ...body,
    };
    appendFileSync(outFile, JSON.stringify(record) + '\n');
    records++;
    const summary = body.msPerOp ? `median ${(body.msPerOp.median * 1000).toFixed(2)} µs/op` : JSON.stringify(body.metrics);
    console.log(`[host-jsi] ${body.workload.id.padEnd(36)} ${summary}`);
  }
  if (values.gates) {
    // A gate that never reported (the process crashed or hung) is a failure; carry the host's
    // concurrency report, which is printed before the crash it usually causes.
    const expected = [
      'native-access-during-sync',
      'many-worklets',
      'resend-shared-graph',
      'long-session-retention',
      'code-cache-after-gc',
      'external-memory-pressure',
      'large-data-tick-churn',
    ].filter((g) => !args.only || args.only.some((o) => g.includes(o)));
    const seen = new Set(lines.map((l) => JSON.parse(l)).filter((b) => b.type === 'gate').map((b) => b.id.replace('desktop/', '')));
    const violation = /CONCURRENCY VIOLATION: ([^\n]*)/.exec(res.stderr ?? '');
    const signal = res.signal ? `killed by ${res.signal}` : `exit ${res.status}`;
    for (const g of expected.filter((x) => !seen.has(x))) {
      const reason = `no result: the host died before the gate finished (${signal})${violation ? `; first concurrency violation: ${violation[1]}` : ''}`;
      appendFileSync(outFile ?? path.join(ROOT, 'results', `gates-desktop-unknown-${stamp}.jsonl`), JSON.stringify({ type: 'gate', id: `desktop/${g}`, metrics: {}, absolute: { ok: false, reason }, impl: core, platform: 'desktop', launch, preset: values.preset, timestamp: new Date().toISOString() }) + '\n');
      console.log(`[gates] FAIL desktop/${g.padEnd(28)} ${reason}`);
      failed = true;
    }
  }
  const sanitizerReports = (res.stderr.match(/WARNING: ThreadSanitizer|ERROR: AddressSanitizer|runtime error:/g) ?? []).length;
  if (res.stderr.trim()) writeFileSync(outFile.replace(/\.jsonl$/, `.l${launch}.stderr.txt`), res.stderr);
  console.log(`[host-jsi] launch ${launch}: exit ${res.status}, ${records} records, sanitizer reports: ${sanitizerReports}, core stats ${JSON.stringify(stats)}`);
  if (res.status !== 0 || sanitizerReports > 0) failed = true;
}
console.log(`[host-jsi] results → ${path.relative(process.cwd(), outFile)}`);
process.exit(failed ? 1 : 0);
