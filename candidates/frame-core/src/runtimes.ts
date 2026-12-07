import type { WorkletFunction, WorkletRuntime } from '@bench/worklets-api';
import { RuntimeKind } from './runtimeKind';
import { ensureInstalled } from './native';
import { createSerializable } from './serializable';
import { isRNRuntime } from './utils';

export type WorkletRuntimeConfig = {
  name?: string;
  initializer?: () => void;
  animationQueuePollingRate?: number;
  enableNetworking?: boolean;
  abortable?: boolean;
  enableEventLoop?: boolean;
  enableLocking?: boolean;
  queue?: 'default' | object | null;
  useDefaultQueue?: boolean;
  customQueue?: object;
};

export const UIRuntimeId = RuntimeKind.UI;

export function createWorkletRuntime(config?: WorkletRuntimeConfig): WorkletRuntime;
export function createWorkletRuntime(name?: string, initializer?: () => void): WorkletRuntime;
export function createWorkletRuntime(
  nameOrConfig?: string | WorkletRuntimeConfig,
  initializerArg?: () => void,
): WorkletRuntime {
  let name = 'anonymous';
  let initializer: (() => void) | undefined = initializerArg;
  let useDefaultQueue = true;
  let customQueue: object | undefined;
  let enableEventLoop = true;
  let enableLocking = true;
  let enableNetworking = true;
  let abortable = false;

  if (typeof nameOrConfig === 'string') {
    name = nameOrConfig;
  } else if (nameOrConfig && typeof nameOrConfig === 'object') {
    if (nameOrConfig.name !== undefined) name = nameOrConfig.name;
    if (nameOrConfig.initializer !== undefined) initializer = nameOrConfig.initializer;
    if (nameOrConfig.enableEventLoop !== undefined) enableEventLoop = nameOrConfig.enableEventLoop;
    if (nameOrConfig.enableLocking !== undefined) enableLocking = nameOrConfig.enableLocking;
    if (nameOrConfig.enableNetworking !== undefined) enableNetworking = nameOrConfig.enableNetworking;
    if (nameOrConfig.abortable !== undefined) abortable = nameOrConfig.abortable;
    if ('queue' in nameOrConfig && nameOrConfig.queue !== undefined) {
      if (nameOrConfig.queue === 'default') {
        useDefaultQueue = true;
      } else if (nameOrConfig.queue === null) {
        useDefaultQueue = false;
      } else {
        useDefaultQueue = false;
        customQueue = nameOrConfig.queue;
      }
    } else if ('useDefaultQueue' in nameOrConfig && nameOrConfig.useDefaultQueue === false) {
      useDefaultQueue = false;
      customQueue = nameOrConfig.customQueue;
    }
  }

  const core = ensureInstalled();
  return core.createWorkletRuntime(
    name,
    initializer ? createSerializable(initializer) : undefined,
    useDefaultQueue,
    customQueue,
    enableEventLoop,
    enableLocking,
    enableNetworking,
    abortable,
  );
}

export function scheduleOnRuntime<Args extends unknown[], ReturnValue>(
  workletRuntime: WorkletRuntime,
  worklet: (...args: Args) => ReturnValue,
  ...args: Args
): void {
  'worklet';
  ensureInstalled().scheduleOnRuntime(
    workletRuntime,
    createSerializable(worklet),
    args.length > 0 ? createSerializable(args) : undefined,
  );
}

export function scheduleOnRuntimeWithId<Args extends unknown[], ReturnValue>(
  runtimeId: number,
  worklet: (...args: Args) => ReturnValue,
  ...args: Args
): void {
  'worklet';
  ensureInstalled().scheduleOnRuntimeWithId(
    runtimeId,
    createSerializable(worklet),
    args.length > 0 ? createSerializable(args) : undefined,
  );
}

export function runOnRuntime<Args extends unknown[], ReturnValue>(
  workletRuntime: WorkletRuntime,
  worklet: (...args: Args) => ReturnValue,
): WorkletFunction<Args, ReturnValue> {
  'worklet';
  const fn = (...args: Args): ReturnValue => {
    scheduleOnRuntime(workletRuntime, worklet, ...args);
    return undefined as ReturnValue;
  };
  return fn as unknown as WorkletFunction<Args, ReturnValue>;
}

export function runOnRuntimeSync<Args extends unknown[], ReturnValue>(
  workletRuntime: WorkletRuntime,
  worklet: (...args: Args) => ReturnValue,
  ...args: Args
): ReturnValue {
  'worklet';
  if (!isRNRuntime()) {
    throw new Error('[Worklets] runOnRuntimeSync cannot be called on Worklet Runtimes outside of the Bundle Mode.');
  }
  return ensureInstalled().runOnRuntimeSync(
    workletRuntime,
    createSerializable(worklet),
    args.length > 0 ? createSerializable(args) : undefined,
  ) as ReturnValue;
}

export function runOnRuntimeSyncWithId<Args extends unknown[], ReturnValue>(
  runtimeId: number,
  worklet: (...args: Args) => ReturnValue,
  ...args: Args
): ReturnValue {
  'worklet';
  if (!isRNRuntime()) {
    throw new Error('[Worklets] runOnRuntimeSyncWithId cannot be called on Worklet Runtimes outside of the Bundle Mode.');
  }
  return ensureInstalled().runOnRuntimeSyncWithId(
    runtimeId,
    createSerializable(worklet),
    args.length > 0 ? createSerializable(args) : undefined,
  ) as ReturnValue;
}

export function runOnRuntimeAsync<Args extends unknown[], ReturnValue>(
  workletRuntime: WorkletRuntime,
  worklet: (...args: Args) => ReturnValue,
  ...args: Args
): Promise<ReturnValue> {
  'worklet';
  if (!isRNRuntime()) {
    throw new Error('[Worklets] runOnRuntimeAsync cannot be called on Worklet Runtimes outside of the Bundle Mode.');
  }
  return ensureInstalled().runOnRuntimeAsync(
    workletRuntime,
    createSerializable(worklet),
    args.length > 0 ? createSerializable(args) : undefined,
  ) as Promise<ReturnValue>;
}

export function runOnRuntimeAsyncWithId<Args extends unknown[], ReturnValue>(
  runtimeId: number,
  worklet: (...args: Args) => ReturnValue,
  ...args: Args
): Promise<ReturnValue> {
  'worklet';
  if (!isRNRuntime()) {
    throw new Error('[Worklets] runOnRuntimeAsyncWithId cannot be called on Worklet Runtimes outside of the Bundle Mode.');
  }
  return ensureInstalled().runOnRuntimeAsyncWithId(
    runtimeId,
    createSerializable(worklet),
    args.length > 0 ? createSerializable(args) : undefined,
  ) as Promise<ReturnValue>;
}

export function abortWorkletRuntime(runtimeId: number): boolean {
  'worklet';
  return ensureInstalled().abortWorkletRuntime(runtimeId);
}

export function getUIRuntimeHolder(): object {
  'worklet';
  return ensureInstalled().getUIRuntimeHolder();
}

export function getUISchedulerHolder(): object {
  'worklet';
  return ensureInstalled().getUISchedulerHolder();
}
