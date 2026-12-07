import { ensureInstalled } from './native';
try {
  ensureInstalled();
} catch {
  // Non-RN / Node typecheck environment
}

export { RuntimeKind } from './runtimeKind';
export {
  getDynamicFeatureFlag,
  getStaticFeatureFlag,
  setDynamicFeatureFlag,
} from './featureFlags';
export {
  getCurrentThreadId,
  getRuntimeKind,
  isBundleModeEnabled,
  isRNRuntime,
  isUIRuntime,
  isWorkerRuntime,
  isWorkletFunction,
  isWorkletRuntime,
  toggleSlowAnimationsOnUIRuntime,
} from './utils';
export {
  createSerializable,
  createSerializableArray,
  createSerializableArrayBuffer,
  createSerializableArrayBufferView,
  createSerializableBigInt,
  createSerializableBoolean,
  createSerializableError,
  createSerializableHostObject,
  createSerializableMap,
  createSerializableNull,
  createSerializableNumber,
  createSerializableObject,
  createSerializableRegExp,
  createSerializableRemoteFunction,
  createSerializableSet,
  createSerializableString,
  createSerializableUndefined,
  createSerializableWorklet,
  getSerializableMapping,
  hasSerializableMapping,
  isSerializableRef,
  isShareableRef,
  makeShareable,
  makeShareableCloneOnUIRecursive,
  makeShareableCloneRecursive,
  registerCustomSerializable,
  removeSerializableMapping,
  serializableMappingCache,
  setSerializableMapping,
  shareableMappingCache,
} from './serializable';
export {
  callMicrotasks,
  executeOnUIRuntimeSync,
  runOnJS,
  runOnRNSync,
  runOnUI,
  runOnUIAsync,
  runOnUISync,
  scheduleOnRN,
  scheduleOnUI,
} from './threads';
export {
  abortWorkletRuntime,
  createWorkletRuntime,
  getUIRuntimeHolder,
  getUISchedulerHolder,
  runOnRuntime,
  runOnRuntimeAsync,
  runOnRuntimeAsyncWithId,
  runOnRuntimeSync,
  runOnRuntimeSyncWithId,
  scheduleOnRuntime,
  scheduleOnRuntimeWithId,
  UIRuntimeId,
} from './runtimes';
export {
  createShareable,
  createSynchronizable,
  isShareable,
  isSynchronizable,
} from './shared';
export { WorkletsModule } from './WorkletsModule';

export type {
  FixedSynchronizable,
  IWorkletsModule,
  MakeShareableClone,
  RegistrationData,
  SerializableRef,
  Shareable,
  ShareableConfig,
  ShareableGuest,
  ShareableGuestDecorator,
  ShareableGuestMeta,
  ShareableGuestProps,
  ShareableHost,
  ShareableHostDecorator,
  ShareableHostMeta,
  ShareableHostProps,
  ShareableRef,
  Synchronizable,
  SynchronizableConfig,
  SynchronizableRef,
  WorkletFunction,
  WorkletRuntime,
  WorkletsModuleProxy,
  WorkletStackDetails,
} from '@bench/worklets-api';
