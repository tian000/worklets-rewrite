'use strict';

/**
 * Clean-room Jest mock for `react-native-worklets` (`react-native-worklets/src/mock`).
 * Mirrors the root 0.14.0 JS exports for Node/Jest test environments without native code.
 */

const RuntimeKind = {
  ReactNative: 1,
  UI: 2,
  Worker: 3,
};

const UIRuntimeId = 2;

const mappingStore = new WeakMap();
const dynamicFlags = new Map();
let nextRuntimeId = 4;

const serializableMappingCache = {
  set(key, value) {
    mappingStore.set(key, value !== undefined ? value : key);
  },
  get(key) {
    return mappingStore.get(key);
  },
  has(key) {
    return mappingStore.has(key);
  },
  delete(key) {
    return mappingStore.delete(key);
  },
};

const shareableMappingCache = serializableMappingCache;

function noop() {}

function identity(value) {
  return value;
}

function getRuntimeKind() {
  return RuntimeKind.ReactNative;
}

function isRNRuntime() {
  return true;
}

function isUIRuntime() {
  return false;
}

function isWorkerRuntime() {
  return false;
}

function isBundleModeEnabled() {
  return false;
}

function getCurrentThreadId() {
  return 0;
}

function isWorkletFunction(value) {
  return typeof value === 'function' && typeof value.__workletHash === 'number';
}

function isWorkletRuntime(value) {
  return Boolean(value && typeof value === 'object' && value.__workletRuntime === true);
}

function toggleSlowAnimationsOnUIRuntime() {}

function enqueueAsync(fn) {
  if (typeof queueMicrotask === 'function') {
    queueMicrotask(fn);
  } else {
    Promise.resolve().then(fn);
  }
}

function scheduleOnUI(worklet, ...args) {
  if (typeof worklet !== 'function') return;
  enqueueAsync(() => worklet(...args));
}

function scheduleOnRN(fn, ...args) {
  if (typeof fn !== 'function') return;
  enqueueAsync(() => fn(...args));
}

function runOnUI(worklet) {
  return (...args) => scheduleOnUI(worklet, ...args);
}

function runOnJS(fn) {
  return (...args) => scheduleOnRN(fn, ...args);
}

function runOnUISync(worklet, ...args) {
  return typeof worklet === 'function' ? worklet(...args) : undefined;
}

function executeOnUIRuntimeSync(worklet) {
  return (...args) => runOnUISync(worklet, ...args);
}

function runOnRNSync(fn, ...args) {
  return typeof fn === 'function' ? fn(...args) : undefined;
}

function runOnUIAsync(worklet, ...args) {
  return Promise.resolve().then(() => (typeof worklet === 'function' ? worklet(...args) : undefined));
}

function callMicrotasks() {}

function createWorkletRuntime(nameOrConfig, initializer) {
  const name =
    typeof nameOrConfig === 'string'
      ? nameOrConfig
      : nameOrConfig && typeof nameOrConfig === 'object' && typeof nameOrConfig.name === 'string'
        ? nameOrConfig.name
        : 'worker';
  const initFn =
    typeof initializer === 'function'
      ? initializer
      : nameOrConfig && typeof nameOrConfig === 'object' && typeof nameOrConfig.initializer === 'function'
        ? nameOrConfig.initializer
        : undefined;
  const rt = {
    __workletRuntime: true,
    name,
    runtimeId: nextRuntimeId++,
  };
  if (initFn) {
    initFn();
  }
  return rt;
}

function scheduleOnRuntime(_runtime, worklet, ...args) {
  if (typeof worklet !== 'function') return;
  enqueueAsync(() => worklet(...args));
}

function scheduleOnRuntimeWithId(_runtimeId, worklet, ...args) {
  if (typeof worklet !== 'function') return;
  enqueueAsync(() => worklet(...args));
}

function runOnRuntime(runtime, worklet) {
  return (...args) => scheduleOnRuntime(runtime, worklet, ...args);
}

function runOnRuntimeSync(_runtime, worklet, ...args) {
  return typeof worklet === 'function' ? worklet(...args) : undefined;
}

function runOnRuntimeSyncWithId(_runtimeId, worklet, ...args) {
  return typeof worklet === 'function' ? worklet(...args) : undefined;
}

function runOnRuntimeAsync(_runtime, worklet, ...args) {
  return Promise.resolve().then(() => (typeof worklet === 'function' ? worklet(...args) : undefined));
}

function runOnRuntimeAsyncWithId(_runtimeId, worklet, ...args) {
  return Promise.resolve().then(() => (typeof worklet === 'function' ? worklet(...args) : undefined));
}

function abortWorkletRuntime() {}

function getUIRuntimeHolder() {
  return { __workletRuntime: true, name: 'UI', runtimeId: UIRuntimeId };
}

function getUISchedulerHolder() {
  return {};
}

function isSerializableRef(value) {
  return Boolean(value && typeof value === 'object' && value.__serializableRef === true);
}

function isShareableRef(value) {
  return isSerializableRef(value);
}

function getSerializableMapping(key) {
  return mappingStore.get(key);
}

function setSerializableMapping(key, value) {
  mappingStore.set(key, value);
}

function hasSerializableMapping(key) {
  return mappingStore.has(key);
}

function removeSerializableMapping(key) {
  return mappingStore.delete(key);
}

function registerCustomSerializable() {}

function createSynchronizable(initialValue) {
  let current = initialValue;
  return {
    __synchronizableRef: true,
    getDirty() {
      return current;
    },
    getBlocking() {
      return current;
    },
    setDirty(value) {
      current = typeof value === 'function' ? value(current) : value;
    },
    setBlocking(value) {
      current = typeof value === 'function' ? value(current) : value;
    },
    lock() {},
    unlock() {},
  };
}

function isSynchronizable(value) {
  return Boolean(value && typeof value === 'object' && value.__synchronizableRef === true);
}

function createShareable(initialValue) {
  return {
    __shareable: true,
    value: initialValue,
  };
}

function isShareable(value) {
  return Boolean(value && typeof value === 'object' && value.__shareable === true);
}

function getDynamicFeatureFlag(name) {
  return Boolean(dynamicFlags.get(name));
}

function setDynamicFeatureFlag(name, value) {
  dynamicFlags.set(name, Boolean(value));
}

function getStaticFeatureFlag() {
  return false;
}

const WorkletsModule = {
  createSerializable: identity,
  createSerializableString: identity,
  createSerializableNumber: identity,
  createSerializableBoolean: identity,
  createSerializableBigInt: identity,
  createSerializableUndefined: () => undefined,
  createSerializableNull: () => null,
  createSerializableTurboModuleLike: identity,
  createSerializableObject: identity,
  createSerializableMap: identity,
  createSerializableSet: identity,
  createSerializableImport: identity,
  createSerializableHostObject: identity,
  createSerializableArray: identity,
  createSerializableInitializer: identity,
  createSerializableFunction: identity,
  createSerializableWorklet: identity,
  createSerializableSynchronizable: createSynchronizable,
  scheduleOnUI,
  executeOnUIRuntimeSync: runOnUISync,
  createWorkletRuntime,
  scheduleOnRuntime,
  runOnRuntimeSync,
  reportFatalErrorOnJS: noop,
  setDynamicFeatureFlag,
  getDynamicFeatureFlag,
  toggleSlowAnimationsOnUIRuntime,
};

const mockExports = {
  RuntimeKind,
  UIRuntimeId,
  getDynamicFeatureFlag,
  getStaticFeatureFlag,
  setDynamicFeatureFlag,
  getCurrentThreadId,
  getRuntimeKind,
  isBundleModeEnabled,
  isRNRuntime,
  isUIRuntime,
  isWorkerRuntime,
  isWorkletFunction,
  isWorkletRuntime,
  toggleSlowAnimationsOnUIRuntime,
  createSerializable: identity,
  createSerializableArray: identity,
  createSerializableArrayBuffer: identity,
  createSerializableArrayBufferView: identity,
  createSerializableBigInt: identity,
  createSerializableBoolean: identity,
  createSerializableError: identity,
  createSerializableHostObject: identity,
  createSerializableMap: identity,
  createSerializableNull: () => null,
  createSerializableNumber: identity,
  createSerializableObject: identity,
  createSerializableRegExp: identity,
  createSerializableRemoteFunction: identity,
  createSerializableSet: identity,
  createSerializableString: identity,
  createSerializableUndefined: () => undefined,
  createSerializableWorklet: identity,
  getSerializableMapping,
  hasSerializableMapping,
  isSerializableRef,
  isShareableRef,
  makeShareable: identity,
  makeShareableCloneOnUIRecursive: identity,
  makeShareableCloneRecursive: identity,
  registerCustomSerializable,
  removeSerializableMapping,
  serializableMappingCache,
  setSerializableMapping,
  shareableMappingCache,
  callMicrotasks,
  executeOnUIRuntimeSync,
  runOnJS,
  runOnRNSync,
  runOnUI,
  runOnUIAsync,
  runOnUISync,
  scheduleOnRN,
  scheduleOnUI,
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
  createShareable,
  createSynchronizable,
  isShareable,
  isSynchronizable,
  WorkletsModule,
};

module.exports = {
  ...mockExports,
  default: mockExports,
};
