import { existsSync } from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import type { Backend } from '../contract/backend.ts';

const BUILTIN: Record<string, string> = {
  reference: './reference/index.ts',
  worker: './worker/index.ts',
};

/**
 * Resolve a backend by name:
 * - `reference`, `worker`: bundled backends;
 * - `<name>`: `candidates/<name>/backend.ts`;
 * - a path to any module exporting `createBackend(): Backend`.
 */
export async function loadBackend(spec: string): Promise<Backend> {
  let url: string;
  if (BUILTIN[spec]) {
    url = new URL(BUILTIN[spec], import.meta.url).href;
  } else {
    const candidate = path.resolve(import.meta.dirname, '../../candidates', spec, 'backend.ts');
    const file = existsSync(candidate) ? candidate : path.resolve(spec);
    if (!existsSync(file)) {
      throw new Error(`Unknown backend "${spec}": not built in, not candidates/${spec}/backend.ts, not a file`);
    }
    url = pathToFileURL(file).href;
  }
  const mod = (await import(url)) as { createBackend?: () => Backend | Promise<Backend> };
  if (typeof mod.createBackend !== 'function') {
    throw new Error(`Backend module ${url} does not export createBackend()`);
  }
  return mod.createBackend();
}
