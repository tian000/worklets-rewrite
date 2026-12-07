import { ensureInstalled } from './native';
import { createSerializable } from './serializable';
import { isRNRuntime } from './utils';

declare const __DEV__: boolean | undefined;

export function scheduleOnUI<Args extends unknown[], ReturnValue>(
  worklet: (...args: Args) => ReturnValue,
  ...args: Args
): void {
  'worklet';
  if (!isRNRuntime()) {
    throw new Error('[Worklets] scheduleOnUI cannot be called on Worklet Runtimes outside of the Bundle Mode.');
  }
  const core = ensureInstalled();
  core.scheduleOnUI(
    createSerializable(worklet),
    args.length > 0 ? createSerializable(args) : undefined,
  );
}

export function runOnUI<Args extends unknown[], ReturnValue>(
  worklet: (...args: Args) => ReturnValue,
): (...args: Args) => void {
  'worklet';
  return (...args: Args) => {
    scheduleOnUI(worklet, ...args);
  };
}

export function runOnUISync<Args extends unknown[], ReturnValue>(
  worklet: (...args: Args) => ReturnValue,
  ...args: Args
): ReturnValue {
  'worklet';
  if (!isRNRuntime()) {
    throw new Error('[Worklets] runOnUISync cannot be called on Worklet Runtimes outside of the Bundle Mode.');
  }
  const core = ensureInstalled();
  return core.runOnUISync(
    createSerializable(worklet),
    args.length > 0 ? createSerializable(args) : undefined,
  ) as ReturnValue;
}

export function executeOnUIRuntimeSync<Args extends unknown[], ReturnValue>(
  worklet: (...args: Args) => ReturnValue,
): (...args: Args) => ReturnValue {
  'worklet';
  return (...args: Args) => runOnUISync(worklet, ...args);
}

export function runOnUIAsync<Args extends unknown[], ReturnValue>(
  worklet: (...args: Args) => ReturnValue,
  ...args: Args
): Promise<ReturnValue> {
  'worklet';
  if (!isRNRuntime()) {
    throw new Error('[Worklets] runOnUIAsync cannot be called on Worklet Runtimes outside of the Bundle Mode.');
  }
  const core = ensureInstalled();
  return core.runOnUIAsync(
    createSerializable(worklet),
    args.length > 0 ? createSerializable(args) : undefined,
  ) as Promise<ReturnValue>;
}

export function scheduleOnRN<Args extends unknown[], ReturnValue>(
  fun: (...args: Args) => ReturnValue,
  ...args: Args
): void {
  'worklet';
  const core = ensureInstalled();
  const stack = typeof __DEV__ !== 'undefined' && __DEV__ ? new Error().stack : undefined;
  core.scheduleOnRN(fun, args.length > 0 ? createSerializable(args) : undefined, stack);
}

export function runOnJS<Args extends unknown[], ReturnValue>(
  fun: (...args: Args) => ReturnValue,
): (...args: Args) => void {
  'worklet';
  return (...args: Args) => {
    scheduleOnRN(fun, ...args);
  };
}

export function runOnRNSync<Args extends unknown[], ReturnValue>(
  fun: (...args: Args) => ReturnValue,
  ...args: Args
): ReturnValue {
  'worklet';
  if (!isRNRuntime()) {
    throw new Error('[Worklets] runOnRNSync cannot be called on Worklet Runtimes outside of the Bundle Mode.');
  }
  const core = ensureInstalled();
  return core.runOnRNSync(
    fun,
    args.length > 0 ? createSerializable(args) : undefined,
  ) as ReturnValue;
}

export function callMicrotasks(): void {
  'worklet';
  ensureInstalled().callMicrotasks();
}
