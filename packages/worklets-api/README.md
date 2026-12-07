# @bench/worklets-api

The public interface a candidate must match to be a drop-in replacement for `react-native-worklets` **0.14.0** (the pinned baseline; see `docs/UPSTREAM-PIN.md`).

- `types/`: the TypeScript declarations published in `react-native-worklets@0.14.0` (`lib/typescript`), unchanged except for removed source-map comments. These are interface only; they contain no implementation. Internal modules are included because the public types reference them.
- `surface.json`: generated list of every export of `index`, with whether it is a value or a type and its declared type. Regenerate with `npm run generate -w @bench/worklets-api` after changing the pin.
- `scripts/check-surface.ts`: type-checks a candidate's entry point against `types/index.d.ts` (every value export present and assignable, every type export present).

The plugin output format, runtime globals and the C++ API Reanimated needs are described in `docs/INTERFACE.md`.

## Attribution

`types/` is derived from react-native-worklets (https://github.com/software-mansion/react-native-reanimated), MIT License. The package's own license file is reproduced in `LICENSE-UPSTREAM`; the repository's license is Copyright (c) 2016 Software Mansion.
