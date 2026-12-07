# Candidates

Each rewrite idea lives in its own folder: `candidates/<idea-name>/`.

```
candidates/<idea-name>/
  backend.ts   # exports createBackend(): Backend (src/contract/backend.ts)
  NOTES.md     # hypothesis, design-doc section, results, conclusion
  ...          # any other code (TS, or a native/ folder for C++/Rust pieces)
```

Start by copying `_template/`:

```bash
cp -R candidates/_template candidates/my-idea
```

Then:

1. Write the hypothesis in `NOTES.md` before writing code.
2. Make conformance pass: `BACKEND=my-idea npm test`.
3. Benchmark against both bundled backends, alternating order:
   `npm run bench -- --backend worker --backend my-idea --rounds 4 --out results/my-idea.jsonl`
4. Compare: `npm run compare -- --baseline worker-baseline results/my-idea.jsonl`
5. Record the commands, numbers and verdict in `NOTES.md`.

Host (Node) results are for iterating on an idea. A go/no-go needs device numbers; see `docs/PROTOCOL.md`.
