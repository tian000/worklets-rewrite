// Minimal stand-in so the interface types compile without installing React Native.
// Only TurboModule is referenced (types/specs/NativeWorkletsModule.d.ts).
declare module 'react-native' {
  export interface TurboModule {
    getConstants?(): object;
  }
}
