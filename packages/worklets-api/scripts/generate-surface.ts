/**
 * Generates surface.json: every export of types/index.d.ts with its kind
 * (value/type), declaration kind, and declared type text. Run after changing
 * the upstream pin; the file is committed so changes show up in review.
 */
import { writeFileSync } from 'node:fs';
import path from 'node:path';
import ts from 'typescript';

const PKG = path.resolve(import.meta.dirname, '..');
const ENTRY = path.join(PKG, 'types/index.d.ts');

const program = ts.createProgram([ENTRY, path.join(PKG, 'shims/react-native.d.ts')], {
  strict: true,
  noEmit: true,
  skipLibCheck: true,
  target: ts.ScriptTarget.ES2022,
  module: ts.ModuleKind.ESNext,
  moduleResolution: ts.ModuleResolutionKind.Bundler,
});
const checker = program.getTypeChecker();
const source = program.getSourceFile(ENTRY);
if (!source) throw new Error(`cannot load ${ENTRY}`);
const moduleSymbol = checker.getSymbolAtLocation(source);
if (!moduleSymbol) throw new Error('index.d.ts has no module symbol');

interface Entry {
  name: string;
  value: boolean;
  type: boolean;
  declaration: string;
  declaredIn: string;
  typeText?: string;
  /** For types: how many type arguments are required / allowed. */
  typeParameters?: { required: number; max: number };
}

const entries: Entry[] = [];
for (const exported of checker.getExportsOfModule(moduleSymbol)) {
  const sym = exported.flags & ts.SymbolFlags.Alias ? checker.getAliasedSymbol(exported) : exported;
  const decl = sym.declarations?.[0];
  const isValue = (sym.flags & ts.SymbolFlags.Value) !== 0;
  const entry: Entry = {
    name: exported.name,
    value: isValue,
    type: (sym.flags & ts.SymbolFlags.Type) !== 0,
    declaration: decl ? ts.SyntaxKind[decl.kind] : 'unknown',
    declaredIn: decl ? path.relative(path.join(PKG, 'types'), decl.getSourceFile().fileName) : 'unknown',
  };
  if ((sym.flags & ts.SymbolFlags.Type) !== 0 && decl) {
    const params =
      ts.isInterfaceDeclaration(decl) || ts.isTypeAliasDeclaration(decl) || ts.isClassDeclaration(decl)
        ? decl.typeParameters ?? ts.factory.createNodeArray()
        : ts.factory.createNodeArray<ts.TypeParameterDeclaration>();
    entry.typeParameters = { required: params.filter((p) => !p.default).length, max: params.length };
  }
  if (isValue && decl) {
    entry.typeText = checker.typeToString(
      checker.getTypeOfSymbolAtLocation(sym, decl),
      undefined,
      ts.TypeFormatFlags.NoTruncation | ts.TypeFormatFlags.UseFullyQualifiedType
    ).replaceAll(path.join(PKG, 'types'), '.');
  }
  entries.push(entry);
}
entries.sort((a, b) => a.name.localeCompare(b.name));

const out = {
  package: 'react-native-worklets',
  version: '0.14.0',
  generatedBy: 'packages/worklets-api/scripts/generate-surface.ts',
  counts: {
    total: entries.length,
    values: entries.filter((e) => e.value).length,
    typeOnly: entries.filter((e) => !e.value).length,
  },
  exports: entries,
};
writeFileSync(path.join(PKG, 'surface.json'), JSON.stringify(out, null, 2) + '\n');
console.log(`surface.json: ${out.counts.total} exports (${out.counts.values} values, ${out.counts.typeOnly} type-only)`);
