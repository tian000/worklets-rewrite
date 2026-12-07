/**
 * Template candidate. It currently delegates to the worker baseline so it
 * passes conformance out of the box; replace the pieces your idea changes.
 *
 * Keep `name` unique: results are grouped by it.
 */
import type { Backend } from '../../src/contract/backend.ts';
import { WorkerBackend } from '../../src/backends/worker/index.ts';

class TemplateBackend extends WorkerBackend {
  override readonly name: string = 'template';
  override readonly version: string = '0';
}

export function createBackend(): Backend {
  return new TemplateBackend();
}
