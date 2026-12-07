import assert from 'node:assert/strict';
import path from 'node:path';
import { test } from 'node:test';
import { checkSurface } from '../scripts/check-surface.ts';

const here = import.meta.dirname;

test('the upstream declarations satisfy their own surface', () => {
  assert.deepEqual(checkSurface(path.join(here, '../types/index.d.ts')), []);
});

test('a partial candidate reports missing and incompatible exports', () => {
  const problems = checkSurface(path.join(here, 'fixtures/partial.ts'));
  const names = new Set(problems.map((p) => p.name));
  assert.ok(names.has('createWorkletRuntime'), 'missing value is reported');
  assert.ok(names.has('runOnUI'), 'wrong signature is reported');
  assert.ok(names.has('SerializableRef'), 'missing type is reported');
  assert.ok(!names.has('RuntimeKind'), 'enum re-exported from @bench/worklets-api/enums is accepted');
  assert.ok(!names.has('isUIRuntime'), 'compatible function is accepted');
  assert.ok(names.has('isWorkletFunction'), 'missing function is reported');
  assert.ok(!names.has('WorkletFunction'), 'present type is accepted');
});
