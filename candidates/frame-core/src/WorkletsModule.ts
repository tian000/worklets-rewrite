import type { IWorkletsModule } from '@bench/worklets-api';
import { ensureInstalled } from './native';

export const WorkletsModule: IWorkletsModule = new Proxy({} as IWorkletsModule, {
  get(_target, prop) {
    const core = ensureInstalled() as unknown as Record<string | symbol, unknown>;
    return core[prop];
  },
});
