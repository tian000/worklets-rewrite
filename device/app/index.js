/**
 * Runs one upstream runtime-test app, chosen by runtime-tests.config.json
 * ({"library": "worklets" | "reanimated" | "bench" | "gates"}). Requires stay inside the branch so
 * a Worklets run never evaluates Reanimated.
 */
import { AppRegistry } from 'react-native';
import { name as appName } from './app.json';

const { library } = require('./runtime-tests.config.json');

if (library === 'bench') {
  const BenchApp = require('./bench/BenchApp').default;
  AppRegistry.registerComponent(appName, () => BenchApp);
} else if (library === 'gates') {
  const GatesApp = require('./gates/GatesApp').default;
  AppRegistry.registerComponent(appName, () => GatesApp);
} else if (library === 'reanimated') {
  const ReanimatedAutoRunApp = require('common-app/runtime-tests/reanimated/AutoRunApp').default;
  AppRegistry.registerComponent(appName, () => ReanimatedAutoRunApp);
} else {
  const WorkletsAutoRunApp = require('common-app/runtime-tests/worklets/AutoRunApp').default;
  AppRegistry.registerComponent(appName, () => WorkletsAutoRunApp);
}
