'use strict';
/**
 * Clean-room Worklets Babel plugin.
 *
 * Output contract (docs/INTERFACE.md section 2): each worklet function F
 * becomes a factory call that returns F with
 *   __closure   captured outer values, in the order `code` destructures them
 *   __workletHash  numeric id of `code`
 *   __initData  { code, location? }, where `code` is a standalone function
 *               expression that reads captures with `let[...]=this.__closure`
 *               and recursion with `this._recur`
 *   __pluginVersion (dev only)
 * Worklet classes (marked with a `__workletClass` field) are compiled to ES5
 * and rebuilt on other runtimes through a `<Name>__classFactory` worklet.
 *
 * Processing happens in a sub-traversal at Program enter, before other
 * plugins and presets touch the file, innermost worklets first.
 */
const crypto = require('crypto');
const path = require('path');
const babelCore = require('@babel/core');
const generate = require('@babel/generator').default;
const rules = require('./rules');

const WORKLET = 'worklet';
const NO_CLOSURE = 'no-worklet-closure';
const LIMIT_HOISTING = 'limit-init-data-hoisting';
const STRIPPED_DIRECTIVES = new Set([WORKLET, NO_CLOSURE, LIMIT_HOISTING]);
const CODE_PLUGINS = [
  '@babel/plugin-transform-async-generator-functions',
  '@babel/plugin-transform-shorthand-properties',
  '@babel/plugin-transform-arrow-functions',
  '@babel/plugin-transform-optional-chaining',
  '@babel/plugin-transform-nullish-coalescing-operator',
  '@babel/plugin-transform-template-literals',
  '@babel/plugin-transform-unicode-regex',
].map((name) => require.resolve(name));
const CLASS_PLUGINS = ['@babel/plugin-transform-class-properties', '@babel/plugin-transform-classes'].map((name) =>
  require.resolve(name)
);
const PRESET_TYPESCRIPT = require.resolve('@babel/preset-typescript');

function defaultPluginVersion() {
  try {
    const pkg = require.resolve('react-native-worklets/package.json', { paths: [process.cwd()] });
    return require(pkg).version;
  } catch {
    return '0.14.0';
  }
}

/** Order function declarations so each comes after the declarations it references. */
function sortByDependencies(decls) {
  const names = new Set(decls.map((d) => d.id.name));
  const deps = new Map(
    decls.map((d) => {
      const text = generate(d.body).code;
      return [d.id.name, [...names].filter((n) => n !== d.id.name && new RegExp(`\\b${n}\\b`).test(text))];
    })
  );
  const out = [];
  const done = new Set();
  const visit = (d, stack = new Set()) => {
    if (done.has(d.id.name) || stack.has(d.id.name)) return;
    stack.add(d.id.name);
    for (const dep of deps.get(d.id.name)) visit(decls.find((x) => x.id.name === dep), stack);
    done.add(d.id.name);
    out.push(d);
  };
  decls.forEach((d) => visit(d));
  return out;
}

/** Parse generated code with the source file's language: TS, TSX, or JS (+JSX). */
function languageOptions(filename) {
  if (filename && /\.tsx$/.test(filename)) {
    return { filename: 'worklet.tsx', presets: [[PRESET_TYPESCRIPT, { isTSX: true, allExtensions: true }]] };
  }
  if (filename && /\.(ts|mts|cts)$/.test(filename)) {
    return { filename: 'worklet.ts', presets: [[PRESET_TYPESCRIPT, {}]] };
  }
  return { filename: 'worklet.js', parserOpts: { plugins: ['jsx'] } };
}

function hashCode(code) {
  const hex = crypto.createHash('sha256').update(code).digest('hex').slice(0, 13);
  return parseInt(hex, 16); // < 2^52, a safe integer
}

function camel(text) {
  return text
    .split(/[^A-Za-z0-9]+/)
    .filter(Boolean)
    .map((part, i) => (i === 0 ? part : part[0].toUpperCase() + part.slice(1)))
    .join('');
}

/** Short, stable file tag used in worklet names (only affects stack traces). */
function fileSlug(filename) {
  if (!filename) return 'anonymous';
  const base = camel(path.basename(filename));
  const nm = filename.split(`${path.sep}node_modules${path.sep}`);
  if (nm.length > 1) {
    const rest = nm[nm.length - 1].split(path.sep);
    const pkg = rest[0].startsWith('@') ? `${rest[0]}/${rest[1]}` : rest[0];
    return `_${camel(pkg)}_${base}`;
  }
  return base;
}

function isFunctionNode(t, node) {
  return t.isFunctionDeclaration(node) || t.isFunctionExpression(node) || t.isArrowFunctionExpression(node) || t.isObjectMethod(node) || t.isClassMethod(node);
}

function hasWorkletDirective(t, node) {
  return t.isBlockStatement(node.body) && node.body.directives.some((d) => d.value.value === WORKLET);
}

/** Own-property lookup, so names like `toString` never hit Object.prototype. */
function own(map, key) {
  return Object.prototype.hasOwnProperty.call(map, key) ? map[key] : undefined;
}

function calleeName(t, callee) {
  if (t.isIdentifier(callee)) return callee.name;
  if (t.isMemberExpression(callee) && !callee.computed && t.isIdentifier(callee.property)) return callee.property.name;
  return null;
}

/** Walk `a.b().c().d` down to its root expression. */
function chainRoot(t, node) {
  let cur = node;
  for (;;) {
    if (t.isCallExpression(cur)) cur = cur.callee;
    else if (t.isMemberExpression(cur)) cur = cur.object;
    else return cur;
  }
}

/** True if a member call's chain starts at `Gesture.<Type>()`. */
function isGestureChain(t, callee) {
  let cur = callee.object;
  while (t.isCallExpression(cur) && t.isMemberExpression(cur.callee)) {
    const inner = cur.callee;
    if (t.isIdentifier(inner.object, { name: 'Gesture' }) && t.isIdentifier(inner.property) && rules.GESTURE_TYPES.has(inner.property.name)) {
      return true;
    }
    cur = inner.object;
  }
  return false;
}

function isLayoutChain(t, callee) {
  const root = chainRoot(t, callee.object);
  if (t.isIdentifier(root)) return rules.LAYOUT_ANIMATIONS.has(root.name);
  if (t.isNewExpression(root) && t.isIdentifier(root.callee)) return rules.LAYOUT_ANIMATIONS.has(root.callee.name);
  return false;
}

module.exports = function workletsPlugin(api, options = {}) {
  const t = api.types;
  const isRelease = api.env() === 'production';
  const pluginVersion = options.pluginVersion ?? defaultPluginVersion();
  const extraGlobals = new Set(options.globals ?? []);

  function isGlobalName(name) {
    return rules.GLOBALS.has(name) || extraGlobals.has(name);
  }

  /** Mark a function-ish argument (or what an identifier argument refers to) as a worklet. */
  function markFunctionArg(argPath, marked) {
    if (!argPath || !argPath.node) return;
    if (argPath.isFunctionExpression() || argPath.isArrowFunctionExpression()) {
      marked.add(argPath.node);
      return;
    }
    if (argPath.isIdentifier()) {
      const binding = argPath.scope.getBinding(argPath.node.name);
      if (!binding) return;
      if (binding.path.isFunctionDeclaration()) marked.add(binding.path.node);
      else if (binding.path.isVariableDeclarator()) markFunctionArg(binding.path.get('init'), marked);
      // React Compiler memoizes callbacks as `let t1; if (...) { t1 = () => ...; } else { t1 = $[n]; }`,
      // so the function arrives through an assignment rather than the declaration.
      for (const violation of binding.constantViolations) {
        if (violation.isAssignmentExpression({ operator: '=' })) markFunctionArg(violation.get('right'), marked);
      }
    }
  }

  function markObjectArg(argPath, marked, keys) {
    if (!argPath || !argPath.node) return;
    if (argPath.isIdentifier()) {
      const binding = argPath.scope.getBinding(argPath.node.name);
      if (!binding) return;
      if (binding.path.isVariableDeclarator()) markObjectArg(binding.path.get('init'), marked, keys);
      // Same React Compiler shape as markFunctionArg: the object literal arrives through an assignment.
      for (const violation of binding.constantViolations) {
        if (violation.isAssignmentExpression({ operator: '=' })) markObjectArg(violation.get('right'), marked, keys);
      }
      return;
    }
    if (!argPath.isObjectExpression()) return;
    for (const prop of argPath.get('properties')) {
      const keyName = !prop.node.computed && t.isIdentifier(prop.node.key) ? prop.node.key.name : t.isStringLiteral(prop.node.key) ? prop.node.key.value : null;
      if (keys && !keys.includes(keyName)) continue;
      if (prop.isObjectMethod() && prop.node.kind === 'method') marked.add(prop.node);
      else if (prop.isObjectProperty()) markFunctionArg(prop.get('value'), marked);
    }
  }

  function markCall(callPath, marked) {
    // CommonJS output calls imports as `(0, _mod.name)(...)`; the callee is the last expression of the sequence.
    let { callee } = callPath.node;
    while (t.isSequenceExpression(callee)) callee = callee.expressions[callee.expressions.length - 1];
    const name = calleeName(t, callee);
    if (!name) return;
    const args = callPath.get('arguments');
    for (const i of own(rules.FUNCTION_ARGS, name) ?? []) markFunctionArg(args[i], marked);
    for (const i of own(rules.OBJECT_ALL_FUNCTIONS_ARGS, name) ?? []) markObjectArg(args[i], marked, null);
    for (const [i, keys] of Object.entries(own(rules.OBJECT_KEY_ARGS, name) ?? {})) markObjectArg(args[Number(i)], marked, keys);
    if (t.isMemberExpression(callee)) {
      if (rules.GESTURE_METHODS.has(name) && isGestureChain(t, callee)) markFunctionArg(args[0], marked);
      if (name === 'withCallback' && isLayoutChain(t, callee)) markFunctionArg(args[0], marked);
    }
  }

  /** Expand classes marked `__workletClass` into ES5 + worklet helpers (see file header). */
  function expandWorkletClasses(programPath, state, fileIsWorklet) {
    const classNames = new Set();
    programPath.traverse({
      ClassDeclaration(classPath) {
        const marker = classPath
          .get('body.body')
          .find((m) => (m.isClassProperty() || m.isClassPrivateProperty()) && t.isIdentifier(m.node.key, { name: '__workletClass' }));
        const topLevel = classPath.parentPath.isProgram() || (classPath.parentPath.isExportDeclaration() && classPath.parentPath.parentPath.isProgram());
        if ((!marker && !(fileIsWorklet && topLevel)) || !classPath.node.id) return;
        if (marker) marker.remove();
        const className = classPath.node.id.name;
        const factoryName = `${className}__classFactory`;
        const classCode = generate(classPath.node).code;
        const es5 = babelCore.transformSync(classCode, {
          babelrc: false,
          configFile: false,
          ...languageOptions(state.filename),
          plugins: CLASS_PLUGINS,
          sourceType: 'script',
          ast: true,
          code: false,
        }).ast.program.body;
        // Helpers become `const` worklets (no hoisting), so order them dependencies-first.
        const helpers = sortByDependencies(es5.filter((s) => t.isFunctionDeclaration(s)));
        const classStatements = es5.filter((s) => !t.isFunctionDeclaration(s));
        for (const h of helpers) h.body.directives.unshift(t.directive(t.directiveLiteral(WORKLET)));
        const factory = t.functionDeclaration(
          t.identifier(factoryName),
          [],
          t.blockStatement(
            [
              ...classStatements,
              t.expressionStatement(
                t.assignmentExpression('=', t.memberExpression(t.identifier(className), t.identifier(factoryName)), t.identifier(factoryName))
              ),
              t.returnStatement(t.identifier(className)),
            ],
            [t.directive(t.directiveLiteral(WORKLET))]
          )
        );
        const iife = t.callExpression(
          t.functionExpression(
            null,
            [],
            t.blockStatement([
              ...helpers,
              factory,
              t.variableDeclaration('const', [t.variableDeclarator(t.identifier(className), t.callExpression(t.identifier(factoryName), []))]),
              t.returnStatement(t.identifier(className)),
            ])
          ),
          []
        );
        const decl = t.variableDeclaration('const', [t.variableDeclarator(t.identifier(className), iife)]);
        if (classPath.parentPath.isExportDefaultDeclaration()) {
          classPath.parentPath.replaceWithMultiple([decl, t.exportDefaultDeclaration(t.identifier(className))]);
        } else if (classPath.parentPath.isExportNamedDeclaration()) {
          classPath.parentPath.replaceWith(t.exportNamedDeclaration(decl, []));
        } else {
          classPath.replaceWith(decl);
        }
        classNames.add(className);
      },
    });
    if (classNames.size > 0) programPath.scope.crawl();
    return classNames;
  }

  return {
    name: 'bench-worklets',
    visitor: {
      Program: {
        enter(programPath, state) {
          const filename = state.filename;
          const slug = fileSlug(filename);
          let counter = 0;
          const fileIsWorklet = programPath.node.directives.some((d) => d.value.value === WORKLET);
          const workletClasses = expandWorkletClasses(programPath, state, fileIsWorklet);

          // 1. Decide which functions are worklets.
          const marked = new Set();
          const fileDirective = programPath.node.directives.findIndex((d) => d.value.value === WORKLET);
          if (fileDirective >= 0) {
            programPath.node.directives.splice(fileDirective, 1);
            for (const stmt of programPath.get('body')) {
              const target = stmt.isExportNamedDeclaration() || stmt.isExportDefaultDeclaration() ? stmt.get('declaration') : stmt;
              if (target.isFunctionDeclaration()) marked.add(target.node);
              else if (target.isVariableDeclaration()) {
                for (const d of target.get('declarations')) {
                  markFunctionArg(d.get('init'), marked);
                  markObjectArg(d.get('init'), marked, null);
                }
              } else if (target.isFunctionExpression() || target.isArrowFunctionExpression()) marked.add(target.node);
            }
          }
          programPath.traverse({
            Function(fnPath) {
              if (hasWorkletDirective(t, fnPath.node)) marked.add(fnPath.node);
            },
            CallExpression(callPath) {
              markCall(callPath, marked);
            },
          });
          if (marked.size === 0) return;

          // 2. Transform marked functions, innermost first (exit order).
          programPath.traverse({
            Function: {
              exit(fnPath) {
                if (!marked.has(fnPath.node)) return;
                if ((fnPath.isClassMethod() || fnPath.isObjectMethod()) && fnPath.node.kind !== 'method') return;
                counter += 1;
                transformWorklet(fnPath, { slug, counter, filename, workletClasses });
              },
            },
          });
        },
      },
    },
  };

  function workletBaseName(fnPath) {
    const node = fnPath.node;
    if (node.id) return node.id.name;
    if ((fnPath.isObjectMethod() || fnPath.isClassMethod()) && t.isIdentifier(node.key)) return node.key.name;
    if (fnPath.parentPath.isVariableDeclarator() && t.isIdentifier(fnPath.parent.id)) return null; // upstream leaves var-assigned anonymous functions unnamed
    return null;
  }

  /** Collect captured identifiers in first-use order. */
  function analyzeClosure(fnPath, workletClasses) {
    const captured = [];
    const seen = new Set();
    let selfName = null;
    const selfNode = fnPath.node;
    const fnScope = fnPath.scope;
    const ownName = selfNode.id ? selfNode.id.name : null;

    function isInside(scope) {
      for (let s = scope; s; s = s.parent) if (s === fnScope) return true;
      return false;
    }

    fnPath.traverse({
      ReferencedIdentifier(idPath) {
        if (idPath.isJSXIdentifier()) return;
        // Type positions (annotations, `as T`, generics) are erased; they never need capturing.
        if (
          idPath.findParent(
            (p) =>
              p === fnPath ||
              p.isTSType() ||
              p.isTSTypeAnnotation() ||
              p.isTSTypeParameterInstantiation() ||
              p.isTSTypeParameterDeclaration() ||
              p.isTSQualifiedName() ||
              p.isTSTypeAliasDeclaration() ||
              p.isTSInterfaceDeclaration() ||
              p.isTSDeclareFunction() ||
              p.isTSModuleDeclaration()
          ) !== fnPath
        ) {
          return;
        }
        const name = idPath.node.name;
        const binding = idPath.scope.getBinding(name);
        if (binding) {
          // Recursion: the function's own name (declaration, named expression, or `const f = <this fn>`).
          if (binding.path.node === selfNode || (binding.path.isVariableDeclarator() && binding.path.node.init === selfNode)) {
            selfName = name;
            return;
          }
          if (isInside(binding.scope)) return;
        } else if (/^_worklet_\d+_init_data$/.test(name)) {
          // Declared by an inner worklet's transform in this pass.
        } else if (isGlobalName(name)) {
          return;
        }
        if (name === ownName && !binding) return;
        // `new X()` inside a worklet: X is treated as a worklet class and rebuilt from X.X__classFactory.
        const usedWithNew = idPath.parentPath.isNewExpression() && idPath.parent.callee === idPath.node;
        if (seen.has(name)) {
          if (usedWithNew) captured.find((c) => c.name === name).isClass = true;
          return;
        }
        seen.add(name);
        captured.push({ name, isClass: usedWithNew });
      },
    });
    return { captured, selfName };
  }

  function transformWorklet(fnPath, ctx) {
    const node = fnPath.node;
    const base = workletBaseName(fnPath);
    const workletName = base ? `${base}_${ctx.slug}${ctx.counter}` : `${ctx.slug}${ctx.counter}`;
    const hasDirective = (value) => t.isBlockStatement(node.body) && node.body.directives.some((d) => d.value.value === value);
    const closureFree = hasDirective(NO_CLOSURE);
    const limitHoisting = hasDirective(LIMIT_HOISTING);
    const analysis = analyzeClosure(fnPath, ctx.workletClasses);
    const captured = closureFree ? [] : analysis.captured;
    const { selfName } = analysis;

    // --- code string -------------------------------------------------------
    const body = t.isBlockStatement(node.body) ? t.cloneNode(node.body, true) : t.blockStatement([t.returnStatement(t.cloneNode(node.body, true))]);
    body.directives = body.directives.filter((d) => !STRIPPED_DIRECTIVES.has(d.value.value));
    const prologue = [];
    if (selfName) {
      prologue.push(t.variableDeclaration('const', [t.variableDeclarator(t.identifier(selfName), t.memberExpression(t.thisExpression(), t.identifier('_recur')))]));
    }
    if (captured.length > 0) {
      prologue.push(
        t.variableDeclaration('let', [
          t.variableDeclarator(
            t.arrayPattern(captured.map((c) => t.identifier(c.isClass ? `${c.name}__classFactory` : c.name))),
            t.memberExpression(t.thisExpression(), t.identifier('__closure'))
          ),
        ])
      );
      for (const c of captured.filter((x) => x.isClass)) {
        prologue.push(t.variableDeclaration('const', [t.variableDeclarator(t.identifier(c.name), t.callExpression(t.identifier(`${c.name}__classFactory`), []))]));
      }
    }
    body.body.unshift(...prologue);
    const codeFn = t.functionExpression(
      t.identifier(workletName),
      node.params.map((p) => t.cloneNode(p, true)),
      body,
      node.generator,
      node.async
    );
    const raw = `(${generate(codeFn, { comments: false }).code});`;
    const transformed = babelCore.transformSync(raw, {
      babelrc: false,
      configFile: false,
      ...languageOptions(ctx.filename),
      plugins: CODE_PLUGINS,
      sourceType: 'script',
      compact: true,
      comments: false,
      retainLines: false,
    }).code;
    const code = transformed.replace(/;\s*$/, '');
    const hash = hashCode(code);

    // --- init data -----------------------------------------------------------
    const initDataId = t.identifier(`_worklet_${hash}_init_data`);
    const initProps = [t.objectProperty(t.identifier('code'), t.stringLiteral(code))];
    if (!isRelease && ctx.filename) {
      const location = options.relativeSourceLocation ? path.relative(process.cwd(), ctx.filename) : ctx.filename;
      initProps.push(t.objectProperty(t.identifier('location'), t.stringLiteral(location)));
    }
    const initDecl = t.variableDeclaration('const', [t.variableDeclarator(initDataId, t.objectExpression(initProps))]);
    const enclosingFn = limitHoisting ? fnPath.parentPath.getFunctionParent() : null;
    if (enclosingFn && t.isBlockStatement(enclosingFn.node.body)) {
      // Keep init data inside the enclosing function (used when that function is closure-free).
      const fnBody = enclosingFn.get('body');
      if (!fnBody.node.body.some((s) => t.isVariableDeclaration(s) && s.declarations.some((d) => t.isIdentifier(d.id, { name: initDataId.name })))) {
        fnBody.unshiftContainer('body', initDecl);
      }
    } else {
      const programPath = fnPath.scope.getProgramParent().path;
      const topStatement = fnPath.find((p) => p.parentPath && p.parentPath.isProgram());
      const declared = programPath.node.body.some((s) => t.isVariableDeclaration(s) && s.declarations.some((d) => t.isIdentifier(d.id, { name: initDataId.name })));
      if (!declared) topStatement.insertBefore(initDecl);
    }

    // --- factory -------------------------------------------------------------
    const localName = base ?? workletName;
    const inPlaceBody = t.isBlockStatement(node.body) ? node.body : t.blockStatement([t.returnStatement(node.body)]);
    inPlaceBody.directives = inPlaceBody.directives.filter((d) => !STRIPPED_DIRECTIVES.has(d.value.value));
    inPlaceBody.directives.unshift(t.directive(t.directiveLiteral('use no memo')));
    const inPlace = t.functionExpression(null, node.params, inPlaceBody, node.generator, node.async);
    const fnId = () => t.identifier(localName);
    const set = (prop, value) => t.expressionStatement(t.assignmentExpression('=', t.memberExpression(fnId(), t.identifier(prop)), value));
    const factoryBody = [t.variableDeclaration('const', [t.variableDeclarator(fnId(), inPlace)])];
    if (captured.length > 0) {
      factoryBody.push(
        set(
          '__closure',
          t.arrayExpression(captured.map((c) => (c.isClass ? t.memberExpression(t.identifier(c.name), t.identifier(`${c.name}__classFactory`)) : t.identifier(c.name))))
        )
      );
    }
    factoryBody.push(set('__workletHash', t.numericLiteral(hash)));
    if (!isRelease) factoryBody.push(set('__pluginVersion', t.stringLiteral(pluginVersion)));
    factoryBody.push(set('__initData', t.cloneNode(initDataId)));
    factoryBody.push(t.returnStatement(fnId()));
    const params = [t.cloneNode(initDataId), ...captured.map((c) => t.identifier(c.name))];
    const factoryCall = t.callExpression(
      t.functionExpression(t.identifier(`${workletName}Factory`), [t.arrayPattern(params)], t.blockStatement(factoryBody)),
      [t.arrayExpression(params.map((p) => t.cloneNode(p)))]
    );

    // --- replace -------------------------------------------------------------
    if (fnPath.isFunctionDeclaration()) {
      const decl = t.variableDeclaration('const', [t.variableDeclarator(t.identifier(node.id ? node.id.name : localName), factoryCall)]);
      if (fnPath.parentPath.isExportDefaultDeclaration()) {
        if (node.id) fnPath.parentPath.replaceWithMultiple([decl, t.exportDefaultDeclaration(t.identifier(node.id.name))]);
        else fnPath.replaceWith(factoryCall);
      } else {
        fnPath.replaceWith(decl);
      }
    } else if (fnPath.isObjectMethod()) {
      fnPath.replaceWith(t.objectProperty(node.key, factoryCall, node.computed));
    } else if (fnPath.isClassMethod()) {
      fnPath.replaceWith(t.classProperty(node.key, factoryCall, null, null, node.computed, node.static));
    } else {
      fnPath.replaceWith(factoryCall);
    }
    fnPath.skip();
  }
};
