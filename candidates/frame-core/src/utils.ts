import type { WorkletFunction } from '@bench/worklets-api';
import { RuntimeKind } from './runtimeKind';
import { ensureInstalled } from './native';

type GlobalWithWorklets = {
  __RUNTIME_KIND?: number;
  _WORKLET?: boolean;
  __frameCore?: {
    getCurrentThreadId?: () => string;
    toggleSlowAnimationsOnUIRuntime?: (isSlow?: boolean) => boolean;
  };
};

export function isBundleModeEnabled(): boolean {
  'worklet';
  return false;
}

export function getRuntimeKind(): RuntimeKind {
  'worklet';
  return ((globalThis as unknown as GlobalWithWorklets).__RUNTIME_KIND as RuntimeKind) ?? RuntimeKind.ReactNative;
}

export function isRNRuntime(): boolean {
  'worklet';
  return getRuntimeKind() === RuntimeKind.ReactNative;
}

export function isUIRuntime(): boolean {
  'worklet';
  return getRuntimeKind() === RuntimeKind.UI;
}

export function isWorkerRuntime(): boolean {
  'worklet';
  return getRuntimeKind() === RuntimeKind.Worker;
}

export function isWorkletRuntime(): boolean {
  'worklet';
  return getRuntimeKind() !== RuntimeKind.ReactNative;
}

export function isWorkletFunction<Args extends unknown[] = unknown[], ReturnValue = unknown>(
  value: unknown,
): value is WorkletFunction<Args, ReturnValue> {
  'worklet';
  return (
    typeof value === 'function' &&
    typeof (value as { __workletHash?: unknown }).__workletHash === 'number'
  );
}

export function getCurrentThreadId(): string {
  'worklet';
  return ensureInstalled().getCurrentThreadId();
}

let slowAnimationsEnabled = false;

export function toggleSlowAnimationsOnUIRuntime(isSlow?: boolean): boolean {
  'worklet';
  const next = isSlow !== undefined ? isSlow : !slowAnimationsEnabled;
  slowAnimationsEnabled = next;
  const core = (globalThis as unknown as GlobalWithWorklets).__frameCore;
  if (core && typeof core.toggleSlowAnimationsOnUIRuntime === 'function') {
    return core.toggleSlowAnimationsOnUIRuntime(next);
  }
  return slowAnimationsEnabled;
}
