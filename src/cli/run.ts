/**
 * Usage:
 *   node --expose-gc src/cli/run.ts --backend <spec> [--backend <spec> ...]
 *        [--only <substring>] [--samples 200] [--warmup 50] [--rounds 1]
 *        [--out results/<file>.jsonl] [--config release]
 *
 * With several backends and --rounds > 1, backend order alternates each
 * round (A B, B A, ...) so drift and thermal effects don't favour one side.
 */
import { appendFileSync, mkdirSync } from 'node:fs';
import path from 'node:path';
import { parseArgs } from 'node:util';
import { loadBackend } from '../backends/load.ts';
import { runWorkload } from '../harness/runner.ts';
import { allWorkloads } from '../workloads/index.ts';

const { values } = parseArgs({
  options: {
    backend: { type: 'string', multiple: true, default: ['worker'] },
    only: { type: 'string', multiple: true },
    samples: { type: 'string', default: '200' },
    warmup: { type: 'string', default: '50' },
    rounds: { type: 'string', default: '1' },
    out: { type: 'string' },
    config: { type: 'string', default: 'node-default' },
    list: { type: 'boolean', default: false },
  },
});

const workloads = allWorkloads().filter((w) => !values.only || values.only.some((s) => w.id.includes(s)));
if (values.list) {
  for (const w of workloads) console.log(`${w.id}\n    ${w.description}`);
  process.exit(0);
}
if (workloads.length === 0) {
  console.error('No workloads match --only');
  process.exit(1);
}

const runId = new Date().toISOString().replace(/[:.]/g, '-');
const out = values.out ?? path.join('results', `${runId}.jsonl`);
mkdirSync(path.dirname(out), { recursive: true });
if (!(globalThis as { gc?: unknown }).gc) {
  console.warn('warning: gc() unavailable; run with --expose-gc (npm run bench does) for scenario metrics.');
}

const rounds = Number(values.rounds);
for (let round = 0; round < rounds; round++) {
  const order = round % 2 === 0 ? values.backend! : [...values.backend!].reverse();
  for (const spec of order) {
    const backend = await loadBackend(spec);
    try {
      for (const w of workloads) {
        const record = await runWorkload(backend, w, {
          runId: `${runId}-r${round}`,
          samples: Number(values.samples),
          warmupSamples: Number(values.warmup),
          buildConfiguration: values.config!,
        });
        appendFileSync(out, JSON.stringify(record) + '\n');
        const summary = record.msPerOp
          ? `median ${(record.msPerOp.median * 1000).toFixed(2)} µs/op  p95 ${(record.msPerOp.p95 * 1000).toFixed(2)} µs/op`
          : Object.entries(record.metrics)
              .map(([k, v]) => `${k}=${Number.isInteger(v) ? v : v.toFixed(3)}`)
              .join(' ');
        console.log(`[round ${round}] ${backend.name.padEnd(18)} ${w.id.padEnd(40)} ${summary}`);
      }
    } finally {
      await backend.dispose();
    }
  }
}
console.log(`\nwrote ${out}`);
