import type {
  FixedSynchronizable,
  Shareable,
  ShareableConfig,
  Synchronizable,
  SynchronizableConfig,
  WorkletRuntime,
} from '@bench/worklets-api';
import { ensureInstalled } from './native';
import { createSerializable } from './serializable';

export function createSynchronizable<TValue extends number | boolean>(
  initialValue: TValue,
  config: SynchronizableConfig & { fixedType: true },
): FixedSynchronizable<TValue>;
export function createSynchronizable<TValue>(
  initialValue: TValue,
  config?: SynchronizableConfig,
): Synchronizable<TValue>;
export function createSynchronizable<TValue>(
  initialValue: TValue,
  config?: SynchronizableConfig,
): Synchronizable<TValue> {
  'worklet';
  const isFixed = Boolean(config?.fixedType);
  if (isFixed && typeof initialValue !== 'number' && typeof initialValue !== 'boolean') {
    throw new Error('[Worklets] `fixedType` requires a number or boolean initial value.');
  }
  return ensureInstalled().createSynchronizable(initialValue, isFixed) as Synchronizable<TValue>;
}

export function isSynchronizable<TValue = unknown>(
  value: unknown,
): value is Synchronizable<TValue> {
  'worklet';
  if (typeof value !== 'object' || value === null) return false;
  return ensureInstalled().isSynchronizable(value);
}

export function createShareable<
  TValue = unknown,
  THostDecorated = unknown,
  TGuestDecorated = unknown,
>(
  hostRuntime: WorkletRuntime | number,
  initialValue: TValue,
  config?: ShareableConfig<TValue, THostDecorated, TGuestDecorated>,
): Shareable<TValue, THostDecorated, TGuestDecorated> {
  'worklet';
  let hostRuntimeId: number;
  if (typeof hostRuntime === 'number') {
    hostRuntimeId = hostRuntime;
  } else if (hostRuntime && typeof hostRuntime === 'object' && typeof hostRuntime.runtimeId === 'number') {
    hostRuntimeId = hostRuntime.runtimeId;
  } else {
    throw new Error('[Worklets] hostRuntimeId must be the runtimeId of a Worklet Runtime.');
  }
  if (!Number.isInteger(hostRuntimeId) || hostRuntimeId < 2) {
    throw new Error('[Worklets] hostRuntimeId must be the runtimeId of a Worklet Runtime.');
  }
  return ensureInstalled().createShareable(
    hostRuntimeId,
    createSerializable(initialValue),
    Boolean(config?.initSynchronously),
    config?.hostDecorator ? createSerializable(config.hostDecorator) : undefined,
    config?.guestDecorator ? createSerializable(config.guestDecorator) : undefined,
  ) as Shareable<TValue, THostDecorated, TGuestDecorated>;
}

export function isShareable<
  TValue = unknown,
  THostDecorated = unknown,
  TGuestDecorated = unknown,
>(
  value: unknown,
): value is Shareable<TValue, THostDecorated, TGuestDecorated> {
  'worklet';
  if (typeof value !== 'object' || value === null) return false;
  return ensureInstalled().isShareable(value);
}
