#!/usr/bin/env node
/**
 * Enforces AGENTS.md rule 1 (clean-room implementation, same interface).
 *
 * 1. No file outside the allowed folders references the upstream checkout
 *    (third_party/reanimated) by path. Allowed: compat/ (upstream tests and
 *    test glue), device/ (app wiring that loads upstream suites), docs/, and
 *    repo config files that declare the submodule.
 * 2. No implementation folder (packages/, candidates/, src/, host-jsi/,
 *    native/) imports the published implementation packages
 *    (react-native-worklets, react-native-reanimated) except as
 *    `import type`. The device app may depend on them as the baseline.
 * 3. No tracked file outside compat/ is a byte-for-byte or
 *    whitespace-normalised copy of an upstream implementation file.
 *
 * Exit code 1 with a list of violations; 0 when clean.
 */
import { createHash } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import { existsSync, readdirSync, readFileSync, statSync } from 'node:fs';
import path from 'node:path';

const ROOT = path.resolve(import.meta.dirname, '..');
const UPSTREAM = path.join(ROOT, 'third_party/reanimated');
const UPSTREAM_IMPL_DIRS = ['packages/react-native-worklets', 'packages/react-native-reanimated'];
const SOURCE_EXT = /\.(c|cc|cpp|cxx|h|hpp|hh|m|mm|swift|kt|kts|java|js|jsx|mjs|cjs|ts|tsx|rs|cmake|gradle|podspec)$|CMakeLists\.txt$/;
const PATH_REF_ALLOWED = [/^compat\//, /^device\//, /^docs\//, /^\.gitmodules$/, /^package\.json$/, /^scripts\/check-clean-room\.mjs$/, /^AGENTS\.md$/, /^README\.md$/];
const IMPL_DIRS = [/^packages\//, /^candidates\//, /^src\//, /^host-jsi\//, /^native\//];
const COPY_ALLOWED = [/^compat\//];
const MIN_COPY_BYTES = 200;

const violations = [];

function repoFiles() {
  const out = execFileSync('git', ['ls-files', '-co', '--exclude-standard'], { cwd: ROOT, encoding: 'utf8' });
  return out
    .split('\n')
    .filter(Boolean)
    .filter((f) => !f.startsWith('third_party/') && !f.startsWith('node_modules/') && !f.includes('/node_modules/'))
    .filter((f) => existsSync(path.join(ROOT, f)) && statSync(path.join(ROOT, f)).isFile());
}

function normalise(buf) {
  return buf.toString('utf8').replace(/\s+/g, '');
}

function hashes(buf) {
  return [
    createHash('sha256').update(buf).digest('hex'),
    'n:' + createHash('sha256').update(normalise(buf)).digest('hex'),
  ];
}

function walk(dir, acc) {
  for (const entry of readdirSync(dir, { withFileTypes: true })) {
    if (entry.name === 'node_modules' || entry.name.startsWith('.')) continue;
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) walk(full, acc);
    else if (SOURCE_EXT.test(entry.name)) acc.push(full);
  }
  return acc;
}

function upstreamHashes() {
  const map = new Map();
  if (!existsSync(UPSTREAM)) {
    console.warn('warning: third_party/reanimated missing (run `npm run submodules`); skipping copy check.');
    return map;
  }
  for (const dir of UPSTREAM_IMPL_DIRS) {
    const abs = path.join(UPSTREAM, dir);
    if (!existsSync(abs)) continue;
    for (const file of walk(abs, [])) {
      const buf = readFileSync(file);
      if (buf.length < MIN_COPY_BYTES) continue;
      for (const h of hashes(buf)) map.set(h, path.relative(UPSTREAM, file));
    }
  }
  return map;
}

const IMPORT_RE = /(?:import\s+(type\s+)?[^'"]*?from\s*|import\s*\(\s*|require\s*\(\s*|export\s+[^'"]*?from\s*)['"]((?:react-native-worklets|react-native-reanimated)(?:\/[^'"]*)?)['"]/g;

const upstream = upstreamHashes();
const files = repoFiles();

for (const rel of files) {
  const buf = readFileSync(path.join(ROOT, rel));
  const text = SOURCE_EXT.test(rel) || /\.(json|md|ya?ml|sh)$/.test(rel) ? buf.toString('utf8') : '';

  if (text.includes('third_party/reanimated') && !PATH_REF_ALLOWED.some((re) => re.test(rel))) {
    violations.push(`${rel}: references third_party/reanimated outside compat/, device/ or docs/`);
  }

  if (IMPL_DIRS.some((re) => re.test(rel)) && SOURCE_EXT.test(rel)) {
    for (const m of text.matchAll(IMPORT_RE)) {
      if (!m[1]) {
        violations.push(`${rel}: imports implementation package "${m[2]}" (only \`import type\` is allowed here)`);
      }
    }
  }

  if (upstream.size > 0 && buf.length >= MIN_COPY_BYTES && !COPY_ALLOWED.some((re) => re.test(rel))) {
    for (const h of hashes(buf)) {
      const match = upstream.get(h);
      if (match) {
        violations.push(`${rel}: identical to upstream implementation file ${match}`);
        break;
      }
    }
  }
}

if (violations.length > 0) {
  console.error(`clean-room check failed (${violations.length}):`);
  for (const v of violations) console.error(`  - ${v}`);
  process.exit(1);
}
console.log(`clean-room check passed (${files.length} files, ${upstream.size / 2} upstream files indexed)`);
