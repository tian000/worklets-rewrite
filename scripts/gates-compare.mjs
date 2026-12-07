#!/usr/bin/env node
/**
 * Decide the regression gates (docs/GATES.md) for a candidate against a baseline.
 *
 *   node scripts/gates-compare.mjs --candidate results/gates-desktop-<candidate>-*.jsonl \
 *        --baseline results/gates-desktop-reference-jsi-*.jsonl [--rules compat/gates.json] [--json]
 *
 * --candidate / --baseline take one or more JSONL files (comma-separated or repeated) of
 * {"type":"gate"} records from host-jsi/scripts/run.mjs --gates or device/scripts/run-gates.mjs.
 * A gate passes when every candidate launch passed its absolute check and every relative rule
 * holds on medians: candidate <op> factor * baseline + slack. Exit code 1 if any gate fails or a
 * gate has no candidate records (unless --partial: then only gates with candidate records are judged,
 * for targeted runs such as run-gates.mjs --only).
 */
import { readFileSync } from 'node:fs';
import path from 'node:path';
import { parseArgs } from 'node:util';

const { values } = parseArgs({
  options: {
    candidate: { type: 'string', multiple: true },
    baseline: { type: 'string', multiple: true },
    rules: { type: 'string', default: path.join(import.meta.dirname, '../compat/gates.json') },
    json: { type: 'boolean', default: false },
    partial: { type: 'boolean', default: false },
  },
});
if (!values.candidate?.length) {
  console.error('usage: gates-compare.mjs --candidate <jsonl>[,...] [--baseline <jsonl>[,...]] [--rules compat/gates.json] [--json]');
  process.exit(2);
}

const files = (list) => (list ?? []).flatMap((f) => f.split(',')).filter(Boolean);
function load(list) {
  const byGate = new Map();
  for (const file of files(list)) {
    for (const line of readFileSync(file, 'utf8').split('\n')) {
      if (!line.startsWith('{')) continue;
      const r = JSON.parse(line);
      if (r.type !== 'gate') continue;
      if (!byGate.has(r.id)) byGate.set(r.id, []);
      byGate.get(r.id).push(r);
    }
  }
  return byGate;
}
const median = (xs) => {
  const v = xs.filter((x) => typeof x === 'number' && Number.isFinite(x)).sort((a, b) => a - b);
  if (!v.length) return undefined;
  const m = Math.floor(v.length / 2);
  return v.length % 2 ? v[m] : (v[m - 1] + v[m]) / 2;
};
const fmt = (x) => (x === undefined ? '–' : Math.abs(x) >= 100 ? x.toFixed(0) : x.toFixed(3).replace(/\.?0+$/, ''));

const rules = JSON.parse(readFileSync(values.rules, 'utf8')).gates;
const candidate = load(values.candidate);
const baseline = load(values.baseline);
const gateIds = values.partial
  ? [...candidate.keys()]
  : [...new Set([...candidate.keys(), ...Object.keys(rules).filter((id) => [...candidate.keys()].some((k) => k.split('/')[0] === id.split('/')[0]))])];

const report = [];
let failed = false;
for (const id of gateIds.sort()) {
  const runs = candidate.get(id) ?? [];
  const base = baseline.get(id) ?? [];
  const entry = { id, launches: runs.length, ok: true, checks: [] };
  if (!runs.length) {
    entry.ok = false;
    entry.checks.push({ check: 'present', ok: false, detail: 'no candidate records' });
  }
  const absFailures = runs.filter((r) => !r.absolute?.ok);
  entry.checks.push({
    check: 'absolute',
    ok: absFailures.length === 0,
    detail: absFailures.length ? `${absFailures.length}/${runs.length} launches failed: ${absFailures[0].absolute?.reason ?? 'no reason'}` : `${runs.length}/${runs.length} launches passed`,
  });
  if (absFailures.length) entry.ok = false;
  for (const rule of rules[id]?.relative ?? []) {
    const c = median(runs.map((r) => r.metrics?.[rule.metric]));
    const b = median(base.map((r) => r.metrics?.[rule.metric]));
    if (b === undefined) {
      entry.checks.push({ check: rule.metric, ok: true, skipped: true, detail: `no baseline value (candidate ${fmt(c)})` });
      continue;
    }
    const limit = rule.factor * b + (rule.op === '<=' ? rule.slack : -rule.slack);
    const ok = c !== undefined && (rule.op === '<=' ? c <= limit : c >= limit);
    entry.checks.push({ check: rule.metric, ok, candidate: c, baseline: b, limit, detail: `${fmt(c)} ${rule.op} ${fmt(limit)} (baseline ${fmt(b)})` });
    if (!ok) entry.ok = false;
  }
  if (!entry.ok) failed = true;
  report.push(entry);
}

if (values.json) {
  console.log(JSON.stringify({ ok: !failed, gates: report }, null, 2));
} else {
  for (const g of report) {
    console.log(`${g.ok ? 'PASS' : 'FAIL'}  ${g.id}  (${g.launches} launch${g.launches === 1 ? '' : 'es'})`);
    for (const c of g.checks) console.log(`      ${c.skipped ? 'skip' : c.ok ? ' ok ' : 'FAIL'}  ${c.check.padEnd(34)} ${c.detail}`);
  }
  console.log(failed ? '\nGATES FAILED' : '\nall gates passed');
}
process.exit(failed ? 1 : 0);
