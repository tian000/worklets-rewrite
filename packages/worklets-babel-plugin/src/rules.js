'use strict';
/**
 * Which identifiers are runtime globals, and which call positions are
 * autoworkletized. Established by black-box observation of the published
 * react-native-worklets 0.14.0 plugin (see docs/INTERFACE.md section 2):
 * candidate names came from the packages' public type declarations and
 * standard JS/RN globals; the published plugin was only run, never read.
 */

/** Undeclared identifiers that are NOT captured into a worklet's closure. */
const GLOBALS = new Set([
  'AbortController', 'AbortSignal', 'AggregateError', 'Array', 'ArrayBuffer', 'Atomics', 'BigInt', 'BigInt64Array',
  'BigUint64Array', 'Blob', 'Boolean', 'DataView', 'Date', 'Error', 'EvalError', 'FileReader', 'FinalizationRegistry',
  'Float32Array', 'Float64Array', 'FormData', 'Function', 'Headers', 'HermesInternal', 'Infinity', 'Int16Array',
  'Int32Array', 'Int8Array', 'Intl', 'Iterator', 'JSON', 'Map', 'Math', 'NaN', 'Number', 'Object', 'Promise', 'Proxy',
  'RangeError', 'ReferenceError', 'Reflect', 'RegExp', 'Request', 'Response', 'Set', 'SharedArrayBuffer', 'String',
  'Symbol', 'SyntaxError', 'TypeError', 'URIError', 'Uint16Array', 'Uint32Array', 'Uint8Array', 'Uint8ClampedArray',
  'WeakMap', 'WeakRef', 'WeakSet', 'WebSocket', 'XMLHttpRequest', '_WORKLET', 'cancelAnimationFrame', 'clearImmediate',
  'clearInterval', 'clearTimeout', 'console', 'decodeURI', 'decodeURIComponent', 'encodeURI', 'encodeURIComponent',
  'escape', 'fetch', 'global', 'globalThis', 'isFinite', 'isNaN', 'navigator', 'parseFloat', 'parseInt', 'performance',
  'queueMicrotask', 'requestAnimationFrame', 'require', 'self', 'setImmediate', 'setInterval', 'setTimeout', 'unescape',
  'window',
  'eval',
  // Never bindings in the first place.
  'undefined', 'arguments',
]);

/** callee name (identifier or member property) -> argument indices that take a worklet function. */
const FUNCTION_ARGS = {
  // react-native-worklets
  runOnUI: [0], runOnUIAsync: [0], runOnUISync: [0], scheduleOnUI: [0], executeOnUIRuntimeSync: [0],
  createWorkletRuntime: [1],
  runOnRuntime: [1], runOnRuntimeAsync: [1], runOnRuntimeAsyncWithId: [1], runOnRuntimeSync: [1],
  runOnRuntimeSyncWithId: [1], scheduleOnRuntime: [1], scheduleOnRuntimeWithId: [1],
  // react-native-reanimated
  useAnimatedStyle: [0], useAnimatedProps: [0], useDerivedValue: [0], useFrameCallback: [0],
  useAnimatedScrollHandler: [0], useAnimatedReaction: [0, 1], createAnimatedPropAdapter: [0],
  withTiming: [2, 3], withSpring: [2, 3], withDecay: [1], withRepeat: [3],
};

/** callee name -> argument indices whose object literal has every function-valued property workletized. */
const OBJECT_ALL_FUNCTIONS_ARGS = {
  useAnimatedScrollHandler: [0],
  useHandler: [0],
  // react-native-gesture-handler 3 hook API
  usePanGesture: [0], useTapGesture: [0], useLongPressGesture: [0], usePinchGesture: [0], useRotationGesture: [0],
  useFlingGesture: [0], useNativeGesture: [0], useManualGesture: [0], useHoverGesture: [0],
};

/** callee name -> { argIndex: [property names] } whose function values are workletized. */
const OBJECT_KEY_ARGS = {
  createWorkletRuntime: { 0: ['initializer'] },
};

/** `Gesture.<Type>()...<method>(fn)` chains (react-native-gesture-handler builder API). */
const GESTURE_TYPES = new Set(['Pan', 'Tap', 'LongPress', 'Rotation', 'Pinch', 'Fling', 'Native', 'Manual', 'Hover', 'Simultaneous', 'Race', 'Exclusive']);
const GESTURE_METHODS = new Set(['onBegin', 'onStart', 'onEnd', 'onFinalize', 'onUpdate', 'onChange', 'onTouchesDown', 'onTouchesMove', 'onTouchesUp', 'onTouchesCancelled']);

/** `<LayoutAnimation>...withCallback(fn)` chains (react-native-reanimated layout animation builders). */
const LAYOUT_ANIMATIONS = new Set([
  'BounceIn', 'BounceInDown', 'BounceInLeft', 'BounceInRight', 'BounceInUp', 'BounceOut', 'BounceOutDown', 'BounceOutLeft',
  'BounceOutRight', 'BounceOutUp', 'CurvedTransition', 'EntryExitTransition', 'FadeIn', 'FadeInDown', 'FadeInLeft',
  'FadeInRight', 'FadeInUp', 'FadeOut', 'FadeOutDown', 'FadeOutLeft', 'FadeOutRight', 'FadeOutUp', 'FadingTransition',
  'FlipInEasyX', 'FlipInEasyY', 'FlipInXDown', 'FlipInXUp', 'FlipInYLeft', 'FlipInYRight', 'FlipOutEasyX', 'FlipOutEasyY',
  'FlipOutXDown', 'FlipOutXUp', 'FlipOutYLeft', 'FlipOutYRight', 'JumpingTransition', 'Layout', 'LightSpeedInLeft',
  'LightSpeedInRight', 'LightSpeedOutLeft', 'LightSpeedOutRight', 'LinearTransition', 'PinwheelIn', 'PinwheelOut',
  'RollInLeft', 'RollInRight', 'RollOutLeft', 'RollOutRight', 'RotateInDownLeft', 'RotateInDownRight', 'RotateInUpLeft',
  'RotateInUpRight', 'RotateOutDownLeft', 'RotateOutDownRight', 'RotateOutUpLeft', 'RotateOutUpRight',
  'SequencedTransition', 'SharedTransition', 'SlideInDown', 'SlideInLeft', 'SlideInRight', 'SlideInUp', 'SlideOutDown',
  'SlideOutLeft', 'SlideOutRight', 'SlideOutUp', 'StretchInX', 'StretchInY', 'StretchOutX', 'StretchOutY', 'ZoomIn',
  'ZoomInDown', 'ZoomInEasyDown', 'ZoomInEasyUp', 'ZoomInLeft', 'ZoomInRight', 'ZoomInRotate', 'ZoomInUp', 'ZoomOut',
  'ZoomOutDown', 'ZoomOutEasyDown', 'ZoomOutEasyUp', 'ZoomOutLeft', 'ZoomOutRight', 'ZoomOutRotate', 'ZoomOutUp',
]);

module.exports = {
  GLOBALS,
  FUNCTION_ARGS,
  OBJECT_ALL_FUNCTIONS_ARGS,
  OBJECT_KEY_ARGS,
  GESTURE_TYPES,
  GESTURE_METHODS,
  LAYOUT_ANIMATIONS,
};
