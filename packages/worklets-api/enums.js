// Runtime values of the public enums in the interface (react-native-worklets 0.14.0).
// Candidates re-export these so their signatures use the same enum declaration
// as types/, which TypeScript requires for enum compatibility.
export var RuntimeKind;
(function (RuntimeKind) {
  RuntimeKind[(RuntimeKind['ReactNative'] = 1)] = 'ReactNative';
  RuntimeKind[(RuntimeKind['UI'] = 2)] = 'UI';
  RuntimeKind[(RuntimeKind['Worker'] = 3)] = 'Worker';
})(RuntimeKind || (RuntimeKind = {}));
