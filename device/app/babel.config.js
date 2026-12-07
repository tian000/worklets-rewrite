const path = require('path');

/**
 * Worklets Babel plugin: the clean-room one from this repo by default.
 * WORKLETS_BABEL_PLUGIN=published switches to the published plugin (used to
 * record the baseline); restart Metro with --reset-cache after switching.
 */
const plugin =
  process.env.WORKLETS_BABEL_PLUGIN === 'published'
    ? 'react-native-worklets/plugin'
    : path.resolve(__dirname, '../../packages/worklets-babel-plugin');

module.exports = {
  presets: ['module:@react-native/babel-preset'],
  plugins: [plugin],
};
