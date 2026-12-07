# compat

Upstream tests and the glue needed to run them against any implementation.

- Upstream test code lives in the pinned submodule `third_party/reanimated` and is loaded from there (Metro `watchFolders` on device) rather than copied. If a test file must be copied or adapted, put it here, keep it recognisable, and add the notice below at the top of the file.
- `runtime-test-observer/`: the native helper module the suites call, adapted from upstream's example app (test glue).
- `BASELINE.md`: suite results for the published baseline on iOS and Android; the gate a candidate must match.
- `exclusions.json` lists upstream tests that are excluded from the compatibility gate, each with a reason (touches internals, Bundle Mode only, fails on baseline, …).

## Attribution

Upstream tests are from https://github.com/software-mansion/react-native-reanimated, MIT License, Copyright (c) 2016 Software Mansion. Copies or adaptations in this folder must carry:

```
// Adapted from software-mansion/react-native-reanimated (MIT License,
// Copyright (c) 2016 Software Mansion), tag 4.8.0, <original path>.
```
