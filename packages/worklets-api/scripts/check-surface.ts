/**
 * Type-checks a candidate's entry point against the pinned public interface.
 *
 *   node packages/worklets-api/scripts/check-surface.ts <candidate entry (.ts/.tsx/.d.ts)>
 *
 * For every value export in surface.json the candidate must export a value
 * assignable to the upstream declaration; for every type-only export it must
 * export a type of that name. Prints one line per problem and exits 1.
 *
 * Enums: re-export them from `@bench/worklets-api/enums` (see README) so the
 * nominal enum types line up.
 */
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import path from 'node:path';
import ts from 'typescript';

export interface SurfaceProblem {
  name: string;
  message: string;
}

const PKG = path.resolve(import.meta.dirname, '..');

export function checkSurface(candidateEntry: string): SurfaceProblem[] {
  const surface = JSON.parse(readFileSync(path.join(PKG, 'surface.json'), 'utf8')) as {
    exports: { name: string; value: boolean; typeParameters?: { required: number } }[];
  };
  const entry = path.resolve(candidateEntry);
  const upstream = path.join(PKG, 'types/index.d.ts');
  const dir = path.join(PKG, '.check');
  mkdirSync(dir, { recursive: true });
  const checkFile = path.join(dir, `check-${process.pid}.ts`);

  // Everything is checked in type positions, so .d.ts entries work too.
  const lines: string[] = [
    `import type * as C from ${JSON.stringify(entry)};`,
    `type U = typeof import(${JSON.stringify(upstream)});`,
    'type Assignable<_A extends B, B> = true;',
  ];
  const lineToName = new Map<number, string>();
  for (const e of surface.exports) {
    lineToName.set(lines.length, e.name);
    if (e.value) {
      lines.push(`export type __v_${e.name} = Assignable<typeof C.${e.name}, U[${JSON.stringify(e.name)}]>;`);
    } else {
      const n = e.typeParameters?.required ?? 0;
      const args = n > 0 ? `<${Array(n).fill('any').join(', ')}>` : '';
      lines.push(`export type __t_${e.name} = C.${e.name}${args};`);
    }
  }
  writeFileSync(checkFile, lines.join('\n') + '\n');

  const program = ts.createProgram([checkFile, path.join(PKG, 'shims/react-native.d.ts')], {
    strict: true,
    noEmit: true,
    skipLibCheck: true,
    target: ts.ScriptTarget.ES2022,
    module: ts.ModuleKind.ESNext,
    moduleResolution: ts.ModuleResolutionKind.Bundler,
    allowImportingTsExtensions: true,
    jsx: ts.JsxEmit.ReactJSX,
  });
  const problems: SurfaceProblem[] = [];
  const diagnostics = [...program.getSyntacticDiagnostics(), ...program.getSemanticDiagnostics()];
  for (const d of diagnostics) {
    const message = ts.flattenDiagnosticMessageText(d.messageText, '\n');
    if (d.file?.fileName === checkFile && d.start !== undefined) {
      const { line } = d.file.getLineAndCharacterOfPosition(d.start);
      problems.push({ name: lineToName.get(line) ?? '(module)', message });
    } else if (d.file) {
      const { line } = d.file.getLineAndCharacterOfPosition(d.start ?? 0);
      problems.push({ name: '(candidate source)', message: `${path.relative(process.cwd(), d.file.fileName)}:${line + 1}: ${message}` });
    } else {
      problems.push({ name: '(compiler)', message });
    }
  }
  return problems;
}

if (import.meta.main) {
  const target = process.argv[2];
  if (!target) {
    console.error('usage: check-surface.ts <candidate entry>');
    process.exit(2);
  }
  const problems = checkSurface(target);
  if (problems.length > 0) {
    console.error(`API surface check failed: ${problems.length} problem(s)`);
    for (const p of problems) console.error(`  - ${p.name}: ${p.message.split('\n')[0]}`);
    process.exit(1);
  }
  console.log('API surface check passed');
}
