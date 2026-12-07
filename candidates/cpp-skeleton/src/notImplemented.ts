/** Placeholders for the parts of the API this skeleton does not implement yet. */
export class NotImplementedError extends Error {
  constructor(name: string) {
    super(`[worklets cpp-skeleton] ${name} is not implemented yet`);
    this.name = 'NotImplementedError';
  }
}

export function notImplemented<T>(name: string): T {
  const fn = () => {
    throw new NotImplementedError(name);
  };
  return fn as unknown as T;
}

/** An object whose every property access throws, for exports that are objects. */
export function notImplementedObject<T>(name: string): T {
  return new Proxy(
    {},
    {
      get(_target, prop) {
        if (prop === Symbol.toPrimitive || prop === 'then' || prop === '$$typeof') return undefined;
        throw new NotImplementedError(`${name}.${String(prop)}`);
      },
    }
  ) as T;
}
