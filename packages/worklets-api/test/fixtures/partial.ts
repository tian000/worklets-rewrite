// Deliberately incomplete candidate used to test the surface check.
export { RuntimeKind } from '../../enums.js';
export function runOnUI(fn: number): void {
  void fn;
}
export function isUIRuntime(): boolean {
  return false;
}
export type WorkletFunction = (...args: unknown[]) => unknown;
