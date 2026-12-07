/**
 * Usage:
 *   node src/cli/compare.ts --baseline <backend-name> results/a.jsonl [results/b.jsonl ...]
 *   node src/cli/compare.ts --by-run --baseline <backend>@<run> results/a.jsonl   (A/A across launches)
 *
 * Groups records by workload and backend (pooling rounds), and prints each
 * backend's median µs/op against the baseline. A delta is only called a
 * difference when the interquartile ranges don't overlap; otherwise it is
 * reported as "overlap" (inconclusive). Scenario metrics are listed side by side.
 */
import { readFileSync } from 'node:fs';
import { parseArgs } from 'node:util';
import type { BenchRecord } from '../harness/record.ts';
import { distribution } from '../harness/stats.ts';

const { values, positionals } = parseArgs({
  options: {
    baseline: { type: 'string' },
    // A/A check: treat each run (launch/round) as its own backend.
    'by-run': { type: 'boolean', default: false },
  },
  allowPositionals: true,
});
if (positionals.length === 0) {
  console.error('usage: compare.ts --baseline <backend-name> <file.jsonl>...');
  process.exit(1);
}

const records: BenchRecord[] = positionals.flatMap((f) =>
  readFileSync(f, 'utf8')
    .split('\n')
    .filter(Boolean)
    .map((l) => JSON.parse(l) as BenchRecord)
    .filter((r) => r.type === 'worklets-rewrite-bench' && r.schemaVersion === 1)
    .map((r) => (values['by-run'] ? { ...r, backend: { ...r.backend, name: `${r.backend.name}@${r.runId.split('-').pop()}` } } : r))
);

const envs = new Set(records.map((r) => `${r.environment.target}/${r.environment.platform}/${r.environment.engine}/${r.environment.buildConfiguration}`));
if (envs.size > 1) {
  console.warn(`warning: mixing environments: ${[...envs].join(', ')}. Compare like with like.`);
}

const byWorkload = new Map<string, Map<string, BenchRecord[]>>();
for (const r of records) {
  const w = byWorkload.get(r.workload.id) ?? new Map<string, BenchRecord[]>();
  const list = w.get(r.backend.name) ?? [];
  list.push(r);
  w.set(r.backend.name, list);
  byWorkload.set(r.workload.id, w);
}

const backends = [...new Set(records.map((r) => r.backend.name))];
const baseline = values.baseline ?? backends[0];
const others = backends.filter((b) => b !== baseline);

function pooled(rs: BenchRecord[]) {
  const perOp = rs.flatMap((r) => r.rawSampleMs.map((ms) => ms / r.method.opsPerSample));
  return distribution(perOp);
}

const us = (ms: number) => (ms * 1000).toFixed(2);
console.log(`baseline: ${baseline}\n`);
console.log(['workload', `${baseline} µs`, ...others.flatMap((o) => [`${o} µs`, 'delta', 'verdict'])].join('\t'));

for (const [id, perBackend] of [...byWorkload].sort(([a], [b]) => a.localeCompare(b))) {
  const base = perBackend.get(baseline);
  if (!base) continue;
  if (base[0].workload.kind === 'scenario') {
    const cells = [id, JSON.stringify(base.at(-1)!.metrics)];
    for (const o of others) {
      const rs = perBackend.get(o);
      cells.push(rs ? JSON.stringify(rs.at(-1)!.metrics) : '-', '', '');
    }
    console.log(cells.join('\t'));
    continue;
  }
  const bd = pooled(base);
  const cells = [id, us(bd.median)];
  for (const o of others) {
    const rs = perBackend.get(o);
    if (!rs) {
      cells.push('-', '-', '-');
      continue;
    }
    const od = pooled(rs);
    const delta = ((od.median - bd.median) / bd.median) * 100;
    const overlap = od.p25 <= bd.p75 && bd.p25 <= od.p75;
    cells.push(us(od.median), `${delta >= 0 ? '+' : ''}${delta.toFixed(1)}%`, overlap ? 'overlap' : delta < 0 ? 'faster' : 'slower');
  }
  console.log(cells.join('\t'));
}
