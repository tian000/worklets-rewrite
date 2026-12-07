import type * as Api from '@bench/worklets-api';

type StaticFlagName = Parameters<typeof Api.getStaticFeatureFlag>[0];
type DynamicFlagName = Parameters<typeof Api.getDynamicFeatureFlag>[0];

const staticFlags: Record<string, boolean> = {
  RUNTIME_TEST_FLAG: false,
  IOS_DYNAMIC_FRAMERATE_ENABLED: true,
  ENABLE_CROSS_RUNTIME_STACK_TRACES: true,
};

const dynamicFlags: Record<string, boolean> = {
  EXAMPLE_DYNAMIC_FLAG: false,
};

type GlobalWithFlags = {
  __frameCore?: {
    getStaticFeatureFlag?(name: string): boolean;
    setDynamicFeatureFlag?(name: string, value: boolean): void;
    getDynamicFeatureFlag?(name: string): boolean;
  };
};

export function getStaticFeatureFlag(name: StaticFlagName): boolean {
  'worklet';
  const core = (globalThis as unknown as GlobalWithFlags).__frameCore;
  if (core && typeof core.getStaticFeatureFlag === 'function') {
    return core.getStaticFeatureFlag(name as string);
  }
  return Boolean(staticFlags[name as string]);
}

export function getDynamicFeatureFlag(name: DynamicFlagName): boolean {
  'worklet';
  const core = (globalThis as unknown as GlobalWithFlags).__frameCore;
  if (core && typeof core.getDynamicFeatureFlag === 'function') {
    return core.getDynamicFeatureFlag(name as string);
  }
  return Boolean(dynamicFlags[name as string]);
}

export function setDynamicFeatureFlag(name: DynamicFlagName, value: boolean): void {
  'worklet';
  dynamicFlags[name as string] = value;
  const core = (globalThis as unknown as GlobalWithFlags).__frameCore;
  if (core && typeof core.setDynamicFeatureFlag === 'function') {
    core.setDynamicFeatureFlag(name as string, value);
  }
}
