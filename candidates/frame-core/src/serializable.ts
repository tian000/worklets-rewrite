import type {
  MakeShareableClone,
  RegistrationData,
  SerializableRef,
  ShareableRef,
} from '@bench/worklets-api';
import { ensureInstalled } from './native';

type FlatSerializableRef<TValue> = TValue extends SerializableRef<infer _> ? TValue : SerializableRef<TValue>;

type GlobalWithMappingStore = {
  __serializableMappingStore?: WeakMap<object, SerializableRef<unknown>>;
  __serializableWeakRefStore?: WeakMap<object, WeakRef<SerializableRef<unknown>>>;
  __serializableWeakMarkerStore?: WeakMap<object, object>;
};

function getMappingStore(): WeakMap<object, SerializableRef<unknown>> {
  'worklet';
  const g = globalThis as unknown as GlobalWithMappingStore;
  if (!g.__serializableMappingStore) {
    g.__serializableMappingStore = new WeakMap<object, SerializableRef<unknown>>();
  }
  return g.__serializableMappingStore;
}

function getWeakRefStore(): WeakMap<object, WeakRef<SerializableRef<unknown>>> {
  'worklet';
  const g = globalThis as unknown as GlobalWithMappingStore;
  if (!g.__serializableWeakRefStore) {
    g.__serializableWeakRefStore = new WeakMap<object, WeakRef<SerializableRef<unknown>>>();
  }
  return g.__serializableWeakRefStore;
}

function getWeakMarkerStore(): WeakMap<object, object> {
  'worklet';
  const g = globalThis as unknown as GlobalWithMappingStore;
  if (!g.__serializableWeakMarkerStore) {
    g.__serializableWeakMarkerStore = new WeakMap<object, object>();
  }
  return g.__serializableWeakMarkerStore;
}

export const serializableMappingCache = {
  set<TValue extends object>(key: TValue, value?: SerializableRef<TValue>): void {
    const target = value !== undefined ? value : (key as unknown as SerializableRef<TValue>);
    getMappingStore().set(key, target as SerializableRef<unknown>);
  },
  get<TValue extends object>(key: TValue): SerializableRef<TValue> | undefined {
    return getMappingStore().get(key) as SerializableRef<TValue> | undefined;
  },
  has(key: object): boolean {
    return getMappingStore().has(key);
  },
  delete(key: object): boolean {
    return getMappingStore().delete(key);
  },
};

export const shareableMappingCache = serializableMappingCache;

export function isSerializableRef<TValue = unknown>(
  value: unknown,
): value is SerializableRef<TValue> {
  'worklet';
  if (typeof value !== 'object' || value === null) {
    return false;
  }
  return ensureInstalled().isSerializableRef(value);
}

export function isShareableRef<TValue = unknown>(
  value: unknown,
): value is ShareableRef<TValue> {
  'worklet';
  return isSerializableRef<TValue>(value);
}

declare const __DEV__: boolean | undefined;

function containsNonWorkletFunction(value: unknown, depth = 0): boolean {
  'worklet';
  if (depth > 8 || value === null || value === undefined) return false;
  if (typeof value === 'function') {
    const w = value as { __workletHash?: unknown; __closure?: unknown[] };
    if (typeof w.__workletHash === 'number') {
      if (Array.isArray(w.__closure)) {
        for (let i = 0; i < w.__closure.length; i++) {
          if (containsNonWorkletFunction(w.__closure[i], depth + 1)) return true;
        }
      }
      return false;
    }
    return true;
  }
  if (typeof value === 'object') {
    if (Array.isArray(value)) {
      for (let i = 0; i < value.length && i < 32; i++) {
        if (containsNonWorkletFunction(value[i], depth + 1)) return true;
      }
      return false;
    }
    const keys = Object.keys(value as Record<string, unknown>);
    for (let i = 0; i < keys.length && i < 32; i++) {
      if (containsNonWorkletFunction((value as Record<string, unknown>)[keys[i]], depth + 1)) return true;
    }
  }
  return false;
}

function freezeObjectInDev(obj: object): void {
  'worklet';
  if (typeof __DEV__ === 'undefined' || !__DEV__) return;
  if (typeof obj !== 'object' && typeof obj !== 'function') return;
  if (obj === null) return;
  if (typeof obj === 'object') {
    const proto = Object.getPrototypeOf(obj);
    if (!Array.isArray(obj) && proto !== Object.prototype && proto !== null) return;
  }
  const keys = Object.keys(obj);
  for (let i = 0; i < keys.length; i++) {
    const key = keys[i];
    const desc = Object.getOwnPropertyDescriptor(obj, key);
    if (!desc || !desc.configurable || !('value' in desc)) continue;
    const val = desc.value;
    try {
      Object.defineProperty(obj, key, {
        enumerable: desc.enumerable,
        configurable: false,
        get() {
          return val;
        },
        set() {
          throw new Error(
            `[Worklets] Tried to modify key \`${key}\` of an object which has been already passed to a worklet.`,
          );
        },
      });
    } catch {
      // ignore non-configurable / host objects
    }
  }
}

export function createSerializable<TValue>(
  value: TValue,
  shouldPersistRemote?: boolean,
): SerializableRef<TValue> {
  'worklet';
  if ((typeof value === 'object' && value !== null) || typeof value === 'function') {
    // Pure-JS O(1) fast path: strong mapping store (no C++ JSI calls)
    const cached = getMappingStore().get(value as object);
    if (cached !== undefined) {
      return cached as SerializableRef<TValue>;
    }
    // Pure-JS O(1) fast path for objects/functions holding non-worklet functions via WeakRef
    // (avoids C++ JSI calls and fresh wrapper allocations on warm cache hits; see the device/warm-cache-and-roundtrip gate)
    if (typeof WeakRef === 'function') {
      const wr = getWeakRefStore().get(value as object);
      if (wr !== undefined) {
        const derefed = wr.deref();
        if (derefed !== undefined) {
          return derefed as SerializableRef<TValue>;
        }
        getWeakRefStore().delete(value as object);
      }
    } else {
      const marker = getWeakMarkerStore().get(value as object);
      if (marker !== undefined) {
        const coreWeak = ensureInstalled() as unknown as {
          derefWeakSerializableRef(m: object): SerializableRef<unknown> | undefined;
        };
        const derefed = coreWeak.derefWeakSerializableRef(marker);
        if (derefed !== undefined) {
          return derefed as SerializableRef<TValue>;
        }
        getWeakMarkerStore().delete(value as object);
      }
    }
    if (typeof value === 'function') {
      const pv = (value as { __pluginVersion?: unknown }).__pluginVersion;
      if (typeof pv === 'string' && pv !== '0.14.0' && pv !== '0.14.0-frame-core.0') {
        throw new Error(
          `[Worklets] Mismatch between JavaScript code version and Worklets Babel plugin version (0.14.0 vs. ${pv})`,
        );
      }
    }
  }
  const core = ensureInstalled() as unknown as {
    createSerializable(v: unknown, persist?: boolean): SerializableRef<unknown>;
    makeWeakSerializableRef(s: SerializableRef<unknown>): object;
  };
  const ref = core.createSerializable(value, Boolean(shouldPersistRemote)) as SerializableRef<TValue>;
  if ((typeof value === 'object' && value !== null) || typeof value === 'function') {
    if (!isSerializableRef(value)) {
      const hasFn = containsNonWorkletFunction(value);
      if (hasFn) {
        if (typeof WeakRef === 'function') {
          getWeakRefStore().set(value as object, new WeakRef(ref as SerializableRef<unknown>));
          getWeakRefStore().set(ref as unknown as object, new WeakRef(ref as SerializableRef<unknown>));
        } else {
          const marker = core.makeWeakSerializableRef(ref as SerializableRef<unknown>);
          getWeakMarkerStore().set(value as object, marker);
        }
      } else {
        getMappingStore().set(value as object, ref as SerializableRef<unknown>);
        getMappingStore().set(ref as unknown as object, ref as SerializableRef<unknown>);
      }
      if (
        typeof __DEV__ !== 'undefined' &&
        __DEV__ &&
        !(typeof value === 'function' && typeof (value as { __workletHash?: unknown }).__workletHash === 'number')
      ) {
        freezeObjectInDev(value as object);
      }
    }
  }
  return ref;
}

export function setSerializableMapping(key: object, value: unknown): void {
  'worklet';
  const ref = isSerializableRef(value) ? value : createSerializable(value);
  getMappingStore().set(key, ref as SerializableRef<unknown>);
  const core = ensureInstalled() as unknown as {
    setSerializableMapping?: (k: object, v: unknown) => void;
  };
  if (typeof core.setSerializableMapping === 'function') {
    core.setSerializableMapping(key, ref);
  }
}

export function getSerializableMapping<TValue extends object>(
  key: TValue,
): SerializableRef<TValue> | undefined {
  'worklet';
  const entry = getMappingStore().get(key);
  if (!entry) return undefined;
  if (isSerializableRef(entry)) {
    return entry as SerializableRef<TValue>;
  }
  const wr = getWeakRefStore().get(key);
  if (wr) {
    const alive = wr.deref();
    if (alive) return alive as SerializableRef<TValue>;
  }
  const core = ensureInstalled() as unknown as {
    derefWeakSerializableRef?: (m: object) => SerializableRef<unknown> | undefined;
  };
  if (typeof core.derefWeakSerializableRef === 'function') {
    return core.derefWeakSerializableRef(entry as unknown as object) as SerializableRef<TValue> | undefined;
  }
  return undefined;
}

export function hasSerializableMapping(key: object): boolean {
  'worklet';
  return getMappingStore().has(key);
}

export function removeSerializableMapping(key: object): boolean {
  'worklet';
  if (isSerializableRef(key)) return false;
  const core = ensureInstalled() as unknown as {
    removeSerializableMapping?: (k: object) => void;
  };
  if (typeof core.removeSerializableMapping === 'function') {
    core.removeSerializableMapping(key);
  }
  return getMappingStore().delete(key);
}

export function createSerializableArray<TValue extends unknown[]>(value: TValue): SerializableRef<TValue> {
  'worklet';
  if (!Array.isArray(value)) {
    throw new Error('[Worklets] `createSerializableArray` expects an Array.');
  }
  return createSerializable(value);
}

export function createSerializableObject<TValue extends object>(value: TValue): SerializableRef<TValue> {
  'worklet';
  if (typeof value !== 'object' || value === null || Array.isArray(value)) {
    throw new Error('[Worklets] `createSerializableObject` expects a plain object.');
  }
  const proto = Object.getPrototypeOf(value);
  if (proto !== Object.prototype && proto !== null) {
    throw new Error('[Worklets] `createSerializableObject` expects a plain object.');
  }
  return createSerializable(value);
}

export function createSerializableMap<TKey, TValue>(value: Map<TKey, TValue>): SerializableRef<Map<TKey, TValue>> {
  'worklet';
  if (!(value instanceof Map)) {
    throw new Error('[Worklets] `createSerializableMap` expects a Map.');
  }
  return createSerializable(value);
}

export function createSerializableSet<TValue>(value: Set<TValue>): SerializableRef<Set<TValue>> {
  'worklet';
  if (!(value instanceof Set)) {
    throw new Error('[Worklets] `createSerializableSet` expects a Set.');
  }
  return createSerializable(value);
}

export function createSerializableError<TValue extends Error>(value: TValue): SerializableRef<TValue> {
  'worklet';
  if (!(value instanceof Error)) {
    throw new Error('[Worklets] `createSerializableError` expects an Error.');
  }
  return createSerializable(value);
}

export function createSerializableRegExp(value: RegExp): SerializableRef<RegExp> {
  'worklet';
  if (!(value instanceof RegExp)) {
    throw new Error('[Worklets] `createSerializableRegExp` expects a RegExp.');
  }
  return createSerializable(value);
}

export function createSerializableArrayBuffer(value: ArrayBuffer): SerializableRef<ArrayBuffer> {
  'worklet';
  if (!(value instanceof ArrayBuffer)) {
    throw new Error('[Worklets] `createSerializableArrayBuffer` expects an ArrayBuffer.');
  }
  return createSerializable(value);
}

export function createSerializableArrayBufferView<TValue extends ArrayBufferView>(
  value: TValue,
): SerializableRef<TValue> {
  'worklet';
  if (!ArrayBuffer.isView(value)) {
    throw new Error('[Worklets] `createSerializableArrayBufferView` expects a typed array or a DataView.');
  }
  return createSerializable(value);
}

export function createSerializableHostObject<TValue extends object>(value: TValue): SerializableRef<TValue> {
  'worklet';
  if (typeof value !== 'object' || value === null) {
    throw new Error('[Worklets] `createSerializableHostObject` expects a host object.');
  }
  return createSerializable(value);
}

export function createSerializableString(value: string): SerializableRef<string> {
  'worklet';
  if (typeof value !== 'string') {
    throw new Error('[Worklets] `createSerializableString` expects a string.');
  }
  return createSerializable(value);
}

export function createSerializableNumber(value: number): SerializableRef<number> {
  'worklet';
  if (typeof value !== 'number') {
    throw new Error('[Worklets] `createSerializableNumber` expects a number.');
  }
  return createSerializable(value);
}

export function createSerializableBoolean(value: boolean): SerializableRef<boolean> {
  'worklet';
  if (typeof value !== 'boolean') {
    throw new Error('[Worklets] `createSerializableBoolean` expects a boolean.');
  }
  return createSerializable(value);
}

export function createSerializableBigInt(value: bigint): SerializableRef<bigint> {
  'worklet';
  if (typeof value !== 'bigint') {
    throw new Error('[Worklets] `createSerializableBigInt` expects a bigint.');
  }
  return createSerializable(value);
}

export function createSerializableNull(value: null): SerializableRef<null> {
  'worklet';
  if (value !== null) {
    throw new Error('[Worklets] `createSerializableNull` expects null.');
  }
  return createSerializable(value);
}

export function createSerializableUndefined(value: undefined): SerializableRef<undefined> {
  'worklet';
  if (value !== undefined) {
    throw new Error('[Worklets] `createSerializableUndefined` expects undefined.');
  }
  return createSerializable(value);
}

export function createSerializableWorklet<TValue extends (...args: never[]) => unknown>(
  value: TValue,
): SerializableRef<TValue> {
  'worklet';
  if (typeof value !== 'function' || typeof (value as { __workletHash?: unknown }).__workletHash !== 'number') {
    throw new Error('[Worklets] `createSerializableWorklet` expects a worklet.');
  }
  return createSerializable(value);
}

export function createSerializableRemoteFunction<TValue extends (...args: never[]) => unknown>(
  value: TValue,
): SerializableRef<TValue> {
  'worklet';
  if (typeof value !== 'function' || typeof (value as { __workletHash?: unknown }).__workletHash === 'number') {
    throw new Error('[Worklets] `createSerializableRemoteFunction` expects a function that is not a worklet.');
  }
  return createSerializable(value);
}

export function makeShareableCloneOnUIRecursive<TValue>(value: TValue): FlatSerializableRef<TValue> {
  'worklet';
  return createSerializable(value) as FlatSerializableRef<TValue>;
}

export const makeShareableCloneRecursive: MakeShareableClone = (<TValue>(
  value: TValue,
): FlatSerializableRef<TValue> => {
  'worklet';
  return createSerializable(value) as FlatSerializableRef<TValue>;
}) as MakeShareableClone;

export function makeShareable<TValue>(value: TValue): TValue {
  'worklet';
  return value;
}

let nextCustomTypeId = 1;
const registeredCustomNames = new Set<string>();

export function registerCustomSerializable<TValue extends object, TPacked extends object>(
  registrationData: RegistrationData<TValue, TPacked>,
): void {
  if (registeredCustomNames.has(registrationData.name)) {
    return;
  }
  registeredCustomNames.add(registrationData.name);
  const typeId = nextCustomTypeId++;
  ensureInstalled().registerCustomSerializable(
    createSerializable(registrationData.determine) as SerializableRef<object>,
    createSerializable(registrationData.pack) as SerializableRef<object>,
    createSerializable(registrationData.unpack) as SerializableRef<object>,
    typeId,
  );
}
