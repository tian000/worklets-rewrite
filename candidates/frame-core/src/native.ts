import type { SerializableRef, WorkletRuntime } from '@bench/worklets-api';

export interface FrameCoreNative {
  createSerializable(value: unknown): SerializableRef<unknown>;
  isSerializableRef(value: unknown): boolean;
  createSerializableWorklet(worklet: object, shouldPersistRemote: boolean): SerializableRef<object>;
  createSerializableRemoteFunction(fn: (...args: unknown[]) => unknown, name?: string): SerializableRef<unknown>;
  createSerializableHostObject(obj: object): SerializableRef<object>;
  createSerializableImport(source: string, imported: string): SerializableRef<unknown>;
  createSerializableTurboModuleLike(props: object, proto: object): SerializableRef<object>;
  createSerializableError(name: string, message: string, stack?: string): SerializableRef<Error>;
  createSerializableRegExp(pattern: string, flags: string): SerializableRef<RegExp>;
  createSerializableArrayBuffer(buf: ArrayBuffer): SerializableRef<ArrayBuffer>;
  createSerializableArrayBufferView(typeName: string, buf: ArrayBuffer, byteOffset: number, length: number): SerializableRef<ArrayBufferView>;
  createSerializableMap(keys: unknown[], values: unknown[]): SerializableRef<Map<unknown, unknown>>;
  createSerializableSet(values: unknown[]): SerializableRef<Set<unknown>>;
  createCustomSerializable(data: SerializableRef<unknown>, typeId: number): SerializableRef<unknown>;
  registerCustomSerializable(determine: SerializableRef<object>, pack: SerializableRef<object>, unpack: SerializableRef<object>, typeId: number): void;
  makeWeakSerializableRef(serializable: SerializableRef<unknown>): object;
  derefWeakSerializableRef(marker: object): SerializableRef<unknown> | undefined;

  scheduleOnUI(worklets: SerializableRef<unknown>, args: SerializableRef<unknown> | undefined, stacks?: string[]): void;
  runOnUISync(worklet: SerializableRef<unknown>, args: SerializableRef<unknown> | undefined, stack?: string): unknown;
  runOnUIAsync(worklet: SerializableRef<unknown>, args: SerializableRef<unknown> | undefined, stack?: string): Promise<unknown>;

  scheduleOnRN(fn: unknown, args: SerializableRef<unknown> | undefined, stack?: string): void;
  runOnRNSync(fn: unknown, args: SerializableRef<unknown> | undefined, stack?: string): unknown;

  createWorkletRuntime(
    name: string,
    initializer: SerializableRef<unknown> | undefined,
    useDefaultQueue: boolean,
    customQueue: object | undefined,
    enableEventLoop: boolean,
    enableLocking: boolean,
    enableNetworking: boolean,
    abortable: boolean,
  ): WorkletRuntime;
  scheduleOnRuntime(rt: WorkletRuntime, worklet: SerializableRef<unknown>, args?: SerializableRef<unknown>, stack?: string, resolve?: unknown, reject?: unknown): void;
  scheduleOnRuntimeWithId(runtimeId: number, worklet: SerializableRef<unknown>, args?: SerializableRef<unknown>, stack?: string, resolve?: unknown, reject?: unknown): void;
  runOnRuntimeSync(rt: WorkletRuntime, worklet: SerializableRef<unknown>, args?: SerializableRef<unknown>, stack?: string): unknown;
  runOnRuntimeSyncWithId(runtimeId: number, worklet: SerializableRef<unknown>, args?: SerializableRef<unknown>, stack?: string): unknown;
  runOnRuntimeAsync(rt: WorkletRuntime, worklet: SerializableRef<unknown>, args?: SerializableRef<unknown>, stack?: string): Promise<unknown>;
  runOnRuntimeAsyncWithId(runtimeId: number, worklet: SerializableRef<unknown>, args?: SerializableRef<unknown>, stack?: string): Promise<unknown>;
  abortWorkletRuntime(runtimeId: number): boolean;
  isRuntimeAlive(runtimeId: number): boolean;

  createSynchronizable(initial: unknown, isFixed: boolean): unknown;
  isSynchronizable(value: unknown): boolean;
  synchronizableGetDirty(ref: unknown): unknown;
  synchronizableGetBlocking(ref: unknown): unknown;
  synchronizableSetBlocking(ref: unknown, value: unknown): void;
  synchronizableSetDirty(ref: unknown, value: number | boolean): void;
  synchronizableLock(ref: unknown): void;
  synchronizableUnlock(ref: unknown): void;

  createShareable(hostRuntimeId: number, initial: SerializableRef<unknown>, initSynchronously: boolean, decorateHost?: SerializableRef<unknown>, decorateGuest?: SerializableRef<unknown>): unknown;
  isShareable(value: unknown): boolean;

  getUIRuntimeHolder(): object;
  getUISchedulerHolder(): object;
  getCurrentThreadId(): string;
  getStaticFeatureFlag(name: string): boolean;
  setDynamicFeatureFlag(name: string, value: boolean): void;
  getDynamicFeatureFlag(name: string): boolean;
  toggleSlowAnimationsOnUIRuntime(isSlow?: boolean): boolean;
  callMicrotasks(): void;
  reportFatalErrorOnJS(message: string, stack: string, name: string): void;
  handlePromise(resolveOrReject: unknown, valueOrError: SerializableRef<unknown>): void;
}

declare function require(id: string): unknown;

function getGlobalCore(): FrameCoreNative | undefined {
  'worklet';
  return (globalThis as { __frameCore?: FrameCoreNative }).__frameCore;
}

let installAttempted = false;

export function ensureInstalled(): FrameCoreNative {
  'worklet';
  const existing = getGlobalCore();
  if (existing) {
    return existing;
  }
  if (!installAttempted) {
    installAttempted = true;
    try {
      // Dynamic require so non-RN / node typecheck environments don't fail
      // eslint-disable-next-line @typescript-eslint/no-require-imports
      const rn = require('react-native') as {
        TurboModuleRegistry?: { get?: (name: string) => { installTurboModule?: () => boolean } | null };
        NativeModules?: { WorkletsModule?: { installTurboModule?: () => boolean } };
      };
      const mod =
        rn?.TurboModuleRegistry?.get?.('WorkletsModule') ??
        rn?.NativeModules?.WorkletsModule;
      if (mod && typeof mod.installTurboModule === 'function') {
        mod.installTurboModule();
      }
    } catch {
      // Fall through to error below if not installed
    }
  }
  const installed = getGlobalCore();
  if (!installed) {
    throw new Error('[worklets frame-core] Native WorkletsModule is not installed');
  }
  return installed;
}
