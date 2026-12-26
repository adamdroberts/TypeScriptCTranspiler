import { tierLargeFunctions } from "./link/large-functions";
import {registerProofCompanionRoots} from "./source-file-expression-proof";
import ts from "typescript";
import { earlyPrivateStaticSemanticsFailure } from "./emit/private-names";
import { preEmitDiagnostics } from "./resilient-checker";
import {
    earlyControlFlowStaticSemanticsFailure,
    type ControlStaticSemanticsFailure,
} from "./control-static-semantics";
import {
    earlyFunctionStaticSemanticsFailure,
    type FunctionStaticSemanticsFailure,
} from "./function-static-semantics";
import { earlyRegExpLiteralFailure, RegExpValidatorUnavailableError } from "./regexp-static-semantics";
import { earlyShortCircuitMixFailure } from "./function-static-semantics";
import { execFile } from "node:child_process";
import * as fsSync from "node:fs";
import * as fs from "node:fs/promises";
import * as path from "node:path";
import * as os from "node:os";
import { createHash } from "node:crypto";
import { promisify } from "node:util";
import { buildProgram, resolvePackageRoot } from "./program";
import { ecmaParseGoal } from "./ecmascript-source";
import { sourceUnitFormat, typeScriptModuleFormat } from "./source-unit-format";
import { buildModuleGraph,moduleLoadFailures } from "./resolve";
import {
    emitProgram,
    type Test262NativeObservationPlan,
} from "./emit/index";
import { invokeCc } from "./link/cc";
import { emitNetPolicyC, NetPolicyError, parseNetPolicy, type NetPolicy } from "./link/net-policy";
import { commonJsRequireSpecifierArgument, staticStringExpressionText, staticStringExpressionTexts } from "./module-specifiers";
import { evaluationSourceRequests, evalSourceIsValid, evalSourceKey, evalSourceRequest, type EvalSourceRequest, type SourceEvalPlan } from "./eval-source";
import { setEvalSourceFamilyClass } from "./eval-source-family";
import { addEvalSourceEntry, addEvalSourceReferrer, setEvalSourceContext } from "./eval-context";
import { setSourceAnalysisWarningWriter, sourceConstructorInvocations, sourceEvaluationInvocations } from "./source-value-flow";
import { declarativeSourceBindingSymbol, sourceDeclarationIntroducesBinding } from "./source-bindings";
import {
    type NativeAddonManifest,
    loadNativeAddonManifest,
    nativeAddonManifestHasEntries,
    nativeAddonPathForSpecifier,
} from "./native-addons";
import {
    dynamicRequireManifestHasEntries,
    dynamicRequireSpecifiersForFile,
    loadDynamicRequireManifest,
    type DynamicRequireManifest,
} from "./dynamic-require";
import {
    loadRuntimeCodeManifest,
    runtimeCodeManifestHasEval,
    type RuntimeCodeManifest,
} from "./runtime-code-aot";
import {
    finiteFunctionConstructorSources,
    functionConstructorExpressionSource,
    functionConstructorSourceIsValid,
    functionConstructorSourceKey,
    type FunctionConstructorEntry,
    type FunctionConstructorSource,
} from "./function-constructor-source";
import {
    formatTsDiagnostics,
    formatUnsupported,
    UnsupportedError,
} from "./diagnostics";
import {
    dynamicImportSpecifiersFromCall,
    moduleRequestFromDeclaration,
    staticModuleRequestResolutionError,
} from "./module-request";
import {
    earlyModuleStaticSemanticsFailure,
    type ModuleStaticSemanticsFailure,
} from "./module-static-semantics";

export interface CompileOptions {
    entry: string;
    output: string;
    /** Independent source records that share this compilation/Realm boundary. */
    additionalRoots?: readonly string[];
    /** Ordered roots to initialize; dependencies are traversed by the module graph. */
    initializationEntries?: readonly string[];
    /** Exact files whose parse/binding goal is Module even without import/export syntax. */
    moduleRoots?: readonly string[];
    /** Separately parsed Script records isolated in the TypeScript binder for AOT runtime evaluation. */
    isolatedScriptRoots?: readonly string[];
    /** Exact JavaScript records whose source-level `@ts-check` directive is ignored out of band. */
    ignoreCheckJsDirectiveRoots?: readonly string[];
    /** Native structured observation mode used only by the non-delegating Test262 host. */
    test262Observation?: Test262NativeObservationPlan;
    /** Override compiler diagnostic output without changing its contents. */
    diagnosticWriter?: (message: string) => void;
    emitCOnly?: boolean;
    buildDir?: string;
    verbose?: boolean;
    /** If true, link without Boehm GC (uses leaking malloc fallback). */
    noGc?: boolean;
    /** If true, optimize for smaller release binaries and strip symbols. */
    release?: boolean;
    /** If true, lower eval/Function to the embedded Node bridge. Requires libnode when linking. */
    unsafeEval?: boolean;
    /** JSON allow-list mapping native addon specifiers to concrete .node paths. */
    nativeAddonManifest?: string;
    /** JSON allow-list of finite dynamic require specifiers compiled into the AOT graph. */
    dynamicRequireManifest?: string;
    /** JSON allow-list of runtime code strings compiled into AOT dispatch. */
    runtimeCodeManifest?: string;
    /** Additional package exports/imports conditions to include in AOT module resolution. */
    customConditions?: string[];
    /** Dispatch backend: threaded libdispatch (default) or single-threaded fallback. */
    dispatch?: "threaded" | "serial";
    /** --allow-net values; when present the binary may reach only the listed hosts. */
    allowNet?: string[];
}

export interface CompileResult {
    exitCode: number;
    buildDir: string;
    mainC: string;
}

const RUNTIME_SOURCES = [
    "tsc_core.c", "tsc_environment.c", "tsc_module.c", "tsc_private.c",
    "tsc_value.c",
    "tsc_iterator.c",
    "tsc_iterator_helpers.c",
    "tsc_string.c",
    "tsc_array.c",
    "tsc_object.c",
    "tsc_map_set.c",
    "tsc_builtin.c",
    "tsc_dataview.c",
    "tsc_numeric_storage.c",
    "tsc_typed_array.c",
    "tsc_array_buffer.c",
    "tsc_atomics.c",
    "tsc_atomics_wait.c",
    "tsc_test262_agent.c",
    "tsc_text_codec.c",
    "tsc_util_owner.c",
    "tsc_regexp.c",
    "tsc_regexp_api.c",
    "tsc_node.c",
    "tsc_url_owner.c",
    "tsc_console_owner.c",
    "tsc_weak_collection.c",
    "tsc_fs_dirent.c",
    "tsc_fs_owner.c",
    "tsc_promise.c"
];
const NODE_EMBED_RUNTIME_SOURCES = ["tsc_node_embed.cc"];
const DISPATCH_RUNTIME_SOURCES = ["tsc_dispatch.c"];
const TEST262_RUNTIME_SOURCES = ["tsc_test262.c"];
const RUNTIME_HEADERS = ["tsc_runtime.h", "tsc_internal.h", "tsc_unicode_data.h", "tsc_array_abi.h", "tsc_array_prototype_methods.def", "tsc_function_prototype_methods.def", "tsc_function_restricted_properties.def", "tsc_global_bindings.def", "tsc_object_prototype_methods.def", "tsc_descriptor_fields.def", "tsc_event_target_options.def", "tsc_callback_timers.def", "tsc_timers_promises.def", "tsc_console_methods.def", "tsc_json_methods.def", "tsc_weak_collections.def", "tsc_collection_methods.def", "tsc_math_methods.def", "tsc_fs_dirent.def", "tsc_fs_operations.def", "tsc_crypto_digest.def", "tsc_crypto_exports.def", "tsc_error_values.def", "tsc_buffer_statics.def", "tsc_buffer_exports.def", "tsc_child_process_operations.def", "tsc_dataview.def", "tsc_typed_array.def", "tsc_typed_array_methods.def", "tsc_array_buffer.def", "tsc_atomics.def", "tsc_test262_agent.def", "tsc_text_codec.def", "tsc_util_exports.def", "tsc_iterator_consumers.def", "tsc_iterator_helpers.def"];
const execFileAsync = promisify(execFile);
const DYNAMIC_REQUIRE_AOT_MESSAGE =
    "dynamic require(variable) needs a finite AOT specifier proof or --dynamic-require-manifest allow-list";
const UNKNOWN_EVAL_AOT_MESSAGE =
    "unknown eval() source requires --runtime-code-manifest allow-list or gated --unsafe-eval embedded Node bridge";

/** ECMAScript module code binds no `require` (nor the other CommonJS wrapper
 * names): a JavaScript module, or a TypeScript file TypeScript emits as an
 * ECMAScript module (.mts, .ts in a "type": "module" scope). There a call of
 * `require` is an unbound reference that throws ReferenceError, not a
 * CommonJS require needing a specifier proof. */
function unboundModuleRequire(sf: ts.SourceFile): boolean {
    if (!ts.isExternalModule(sf) || sourceUnitFormat(sf) === "commonjs") return false;
    return /\.[cm]?jsx?$/i.test(sf.fileName) || typeScriptModuleFormat(sf.fileName) === "module";
}

interface PermanentLimitDiagnostic {
    node: ts.Node;
    message: string;
}

function moduleStaticSemanticsDiagnostics(
    program: ts.Program,
    moduleRoots: readonly string[] = [],
): ModuleStaticSemanticsFailure[] {
    const explicitModuleRoots = new Set(moduleRoots.map((filename) => path.resolve(filename)));
    const hasModuleSyntax = (sourceFile: ts.SourceFile): boolean => sourceFile.statements.some((statement) =>
        ts.isImportDeclaration(statement) ||
        ts.isExportDeclaration(statement) ||
        ts.isExportAssignment(statement) ||
        ts.isNamespaceExportDeclaration(statement) ||
        ts.canHaveModifiers(statement) &&
            (ts.getModifiers(statement)?.some((modifier) =>
                modifier.kind === ts.SyntaxKind.ExportKeyword ||
                modifier.kind === ts.SyntaxKind.DefaultKeyword) ?? false));
    const failures: ModuleStaticSemanticsFailure[] = [];
    for (const sourceFile of program.getSourceFiles()) {
        if (sourceFile.isDeclarationFile || /\.json$/i.test(sourceFile.fileName)) continue;
        if (!hasModuleSyntax(sourceFile) && !explicitModuleRoots.has(path.resolve(sourceFile.fileName)) && ecmaParseGoal(sourceFile) !== "module") continue;
        const failure = earlyModuleStaticSemanticsFailure(sourceFile);
        if (failure) failures.push(failure);
    }
    return failures;
}

function controlStaticSemanticsDiagnostics(
    program: ts.Program,
): ControlStaticSemanticsFailure[] {
    const failures: ControlStaticSemanticsFailure[] = [];
    for (const sourceFile of program.getSourceFiles()) {
        if (sourceFile.isDeclarationFile || /\.json$/i.test(sourceFile.fileName)) continue;
        const failure = earlyControlFlowStaticSemanticsFailure(sourceFile);
        if (failure) failures.push(failure);
    }
    return failures;
}

function functionStaticSemanticsDiagnostics(
    program: ts.Program,
    scripts: ReadonlySet<string> = new Set(),
): FunctionStaticSemanticsFailure[] {
    const failures: FunctionStaticSemanticsFailure[] = [];
    for (const sourceFile of program.getSourceFiles()) {
        if (sourceFile.isDeclarationFile || /\.json$/i.test(sourceFile.fileName)) continue;
        const failure = earlyFunctionStaticSemanticsFailure(sourceFile, undefined, scripts.has(path.resolve(sourceFile.fileName)));
        if (failure) failures.push(failure);
    }
    return failures;
}

function regExpStaticSemanticsDiagnostics(
    program: ts.Program,
): FunctionStaticSemanticsFailure[] {
    const failures: FunctionStaticSemanticsFailure[] = [];
    for (const sourceFile of program.getSourceFiles()) {
        if (sourceFile.isDeclarationFile || /\.json$/i.test(sourceFile.fileName)) continue;
        const failure = earlyRegExpLiteralFailure(sourceFile) ?? earlyShortCircuitMixFailure(sourceFile);
        if (failure) failures.push(failure);
    }
    return failures;
}

function permanentLimitDiagnostics(
    program: ts.Program,
    libCoreDts: string,
    opts: {
        unsafeEval?: boolean;
        nativeAddons?: NativeAddonManifest;
        dynamicRequires?: DynamicRequireManifest;
        runtimeCode?: RuntimeCodeManifest;
        test262Observation?: Test262NativeObservationPlan;
        sourceEval?: SourceEvalPlan;
        functionEntries?: readonly FunctionConstructorEntry[];
        sourceRoots?: readonly string[];
    } = {},
): PermanentLimitDiagnostic[] {
    const diagnostics: PermanentLimitDiagnostic[] = [];
    const checker = program.getTypeChecker();
    const finiteEvalCalls = new Map<ts.Node, boolean>();
    const sourceEval = opts.sourceEval ?? opts.test262Observation;
    if (sourceEval) for (const invocation of sourceEvaluationInvocations(program,{host:opts.test262Observation?"test262" as const:"runtime" as const,roots: opts.sourceRoots, functions: opts.functionEntries, evaluations:[
        // Each entry keeps its kind, as in the emit pass: the analysis gives an
        // eval or Script source the environment of the Realm that runs it.
        ...(sourceEval.agentEntries ?? []).map(entry => ({ ...entry, kind: "agent" as const })),
        ...(sourceEval.evalScriptEntries ?? []).map(entry => ({ ...entry, kind: "script" as const })),
        ...(sourceEval.directEvalEntries ?? []).map(entry => ({ ...entry, kind: "direct" as const })),
        ...(sourceEval.indirectEvalEntries ?? []).map(entry => ({ ...entry, kind: "indirect" as const })),
    ]})) {
        if (invocation.operation !== "eval") continue;
        const entries = invocation.direct ? sourceEval.directEvalEntries : sourceEval.indirectEvalEntries;
        const represented = invocation.choices !== null && invocation.choices.every(source =>
            entries?.some(entry => entry.source === source));
        finiteEvalCalls.set(invocation.node,(finiteEvalCalls.get(invocation.node) ?? true) && represented);
        if (!represented && !opts.unsafeEval && !runtimeCodeManifestHasEval(opts.runtimeCode ?? {eval:[],functions:[]}))
            diagnostics.push({node:invocation.node,message:UNKNOWN_EVAL_AOT_MESSAGE});
    }
    for (const sf of program.getSourceFiles()) {
        if (sf.isDeclarationFile || sf.fileName === libCoreDts) continue;
        const visit = (node: ts.Node): void => {
            if (ts.isImportDeclaration(node) || ts.isExportDeclaration(node)) {
                const spec = node.moduleSpecifier;
                const moduleRequest = moduleRequestFromDeclaration(node);
                if (moduleRequest?.error) {
                    diagnostics.push({ node: node.attributes ?? node, message: moduleRequest.error });
                } else if (moduleRequest?.request && spec && ts.isStringLiteralLike(spec)) {
                    const resolved = ts.resolveModuleName(
                        moduleRequest.request.specifier,
                        sf.fileName,
                        program.getCompilerOptions(),
                        ts.sys,
                    ).resolvedModule;
                    if (resolved) {
                        const message = staticModuleRequestResolutionError(
                            moduleRequest.request,
                            resolved.resolvedFileName,
                        );
                        if (message) diagnostics.push({ node: node.attributes ?? spec, message });
                    }
                }
                if (spec && ts.isStringLiteral(spec) && isNativeAddonSpecifier(spec.text)) {
                    if (!opts.nativeAddons || !nativeAddonPathForSpecifier(opts.nativeAddons, spec.text, sf.fileName)) {
                        diagnostics.push({
                            node: spec,
                            message:
                                "native C++ addon modules (*.node) require --native-addon-manifest allow-list entry",
                        });
                    }
                } else if (spec && ts.isStringLiteral(spec)) {
                    const message = nativeAddonPackageMessage(spec.text, sf.fileName, opts.nativeAddons);
                    if (message) diagnostics.push({ node: spec, message });
                }
            } else if (ts.isCallExpression(node)) {
                const expr = node.expression;
                if (ts.isIdentifier(expr)) {
                    if (expr.text === "eval" && isUnshadowedGlobalBindingIdentifier(expr, checker)) {
                        const canDispatchRuntimeManifest =
                            !!(opts.runtimeCode && runtimeCodeManifestHasEval(opts.runtimeCode));
                        const canDispatchFiniteEval = finiteEvalCalls.get(node) === true;
                        const canCompileWithoutDelegation = node.arguments.length === 0 || canDispatchFiniteEval;
                        if (
                            !opts.unsafeEval &&
                            !canCompileWithoutDelegation &&
                            !canDispatchRuntimeManifest &&
                            !canDispatchFiniteEval &&
                            !diagnostics.some(diagnostic => diagnostic.node === node)
                        ) {
                            diagnostics.push({
                                node,
                                message: UNKNOWN_EVAL_AOT_MESSAGE,
                            });
                        }
                    } else if (expr.text === "require" && !unboundModuleRequire(sf)) {
                        const spec = commonJsRequireSpecifierArgument(node,new Set(),new Set());
                        const literalSpecs = spec ? stringSpecifierTexts(spec) : [];
                        if (literalSpecs.length > 0) {
                            addNativeAddonDiagnostics(node, literalSpecs, sf.fileName, opts, diagnostics);
                        } else if (opts.dynamicRequires && dynamicRequireManifestHasEntries(opts.dynamicRequires)) {
                            const specifiers = dynamicRequireSpecifiersForFile(opts.dynamicRequires, sf.fileName);
                            if (specifiers.length > 0) {
                                addNativeAddonDiagnostics(node, specifiers, sf.fileName, opts, diagnostics);
                            } else {
                                diagnostics.push({
                                    node,
                                    message: DYNAMIC_REQUIRE_AOT_MESSAGE,
                                });
                            }
                        } else {
                            diagnostics.push({
                                node,
                                message: DYNAMIC_REQUIRE_AOT_MESSAGE,
                            });
                        }
                    }
                } else if (isModuleRequireAccess(expr)) {
                    const spec = commonJsRequireSpecifierArgument(node,new Set(),new Set());
                    const literalSpecs = spec ? stringSpecifierTexts(spec) : [];
                    if (literalSpecs.length > 0) {
                        addNativeAddonDiagnostics(node, literalSpecs, sf.fileName, opts, diagnostics);
                    } else if (opts.dynamicRequires && dynamicRequireManifestHasEntries(opts.dynamicRequires)) {
                        const specifiers = dynamicRequireSpecifiersForFile(opts.dynamicRequires, sf.fileName);
                        if (specifiers.length > 0) {
                            addNativeAddonDiagnostics(node, specifiers, sf.fileName, opts, diagnostics);
                        } else {
                            diagnostics.push({
                                node,
                                message: DYNAMIC_REQUIRE_AOT_MESSAGE,
                            });
                        }
                    } else {
                        diagnostics.push({
                            node,
                            message: DYNAMIC_REQUIRE_AOT_MESSAGE,
                        });
                    }
                } else if (expr.kind === ts.SyntaxKind.ImportKeyword) {
                    // A specifier without a finite proof compiles to a
                    // runtime rejection: the module set is fixed at build
                    // time, so an unproven string names no AOT module.
                    const spec = node.arguments[0];
                    const literalSpec = spec ? stringSpecifierText(spec) : null;
                    if (literalSpec && isNativeAddonSpecifier(literalSpec)) {
                        if (!opts.nativeAddons || !nativeAddonPathForSpecifier(opts.nativeAddons, literalSpec, sf.fileName)) {
                            diagnostics.push({
                                node,
                                message:
                                    "native C++ addon modules (*.node) require --native-addon-manifest allow-list entry",
                            });
                        }
                    } else if (literalSpec) {
                        const message = nativeAddonPackageMessage(literalSpec, sf.fileName, opts.nativeAddons);
                        if (message) diagnostics.push({ node, message });
                    }
                }
            }
            ts.forEachChild(node, visit);
        };
        visit(sf);
    }
    return diagnostics;
}

function isGlobalEvalOrFunctionValueReference(node: ts.Identifier, checker: ts.TypeChecker): boolean {
    const parent = node.parent;
    if (!parent) return false;

    if (ts.isPropertyAccessExpression(parent) && parent.name === node) {
        return ts.isIdentifier(parent.expression) && parent.expression.text === "globalThis";
    }
    if (ts.isPropertyAssignment(parent) && parent.name === node) return false;
    if (ts.isMethodDeclaration(parent) && parent.name === node) return false;
    if (ts.isPropertyDeclaration(parent) && parent.name === node) return false;
    if (ts.isPropertySignature(parent) && parent.name === node) return false;
    if (ts.isMethodSignature(parent) && parent.name === node) return false;
    if (ts.isBindingElement(parent) && parent.propertyName === node) return false;
    if (ts.isImportSpecifier(parent) && parent.name === node) return false;
    if (ts.isExportSpecifier(parent) && parent.name === node) return false;
    if (ts.isNamespaceImport(parent) && parent.name === node) return false;
    if (ts.isImportClause(parent) && parent.name === node) return false;
    if (ts.isCallExpression(parent) && parent.expression === node) return false;
    if (ts.isNewExpression(parent) && parent.expression === node) return false;

    // Reading the intrinsic prototype cannot itself compile or execute source
    // text. The runtime exposes a fail-closed Function constructor through its
    // `constructor` property, so this exemption cannot bypass the AOT gate.
    if (
        node.text === "Function" &&
        ts.isPropertyAccessExpression(parent) &&
        parent.expression === node &&
        parent.name.text === "prototype"
    ) {
        return false;
    }

    return isUnshadowedGlobalBindingIdentifier(node, checker);
}

function isUnshadowedGlobalBindingIdentifier(node: ts.Identifier, checker: ts.TypeChecker): boolean {
    const sym = declarativeSourceBindingSymbol(checker, node);
    if (!sym) return true;
    const source = node.getSourceFile();
    return !(sym.declarations ?? []).some((decl) => decl.getSourceFile() === source && sourceDeclarationIntroducesBinding(decl));
}

interface DispatchLinkOptions {
    includeDir: string;
    libDir: string;
}

/** Locate an installed libdispatch (swift-corelibs-libdispatch). Honors
 *  TSC2C_LIBDISPATCH_PREFIX, then falls back to conventional prefixes. */
export function findDispatchLinkOptions(): DispatchLinkOptions | null {
    const prefixes = process.env.TSC2C_LIBDISPATCH_PREFIX
        ? [process.env.TSC2C_LIBDISPATCH_PREFIX]
        : ["/usr/local", "/usr", "/usr/share/swift/usr", "/usr/local/swift/usr"];
    for (const prefix of prefixes) {
        const layouts = [
            {
                includeDir: path.join(prefix, "include"),
                libDirs: [path.join(prefix, "lib"), path.join(prefix, "lib64"), path.join(prefix, "lib", "x86_64-linux-gnu")],
            },
            {
                includeDir: path.join(prefix, "lib", "swift"),
                libDirs: [path.join(prefix, "lib", "swift", "linux")],
            },
        ];
        for (const layout of layouts) {
            if (!fsSync.existsSync(path.join(layout.includeDir, "dispatch", "dispatch.h"))) continue;
            for (const libDir of layout.libDirs) {
                if (
                    fsSync.existsSync(path.join(libDir, "libdispatch.so")) ||
                    fsSync.existsSync(path.join(libDir, "libdispatch.a"))
                ) {
                    return { includeDir: layout.includeDir, libDir };
                }
            }
        }
    }
    return null;
}

interface NodeEmbedLinkOptions {
    includeDir: string;
    libnode: string;
    rpath?: string;
}

interface LibuvLinkOptions {
    library: string;
    rpath?: string;
}

/** Locate a runtime libuv shared library. The distribution image may ship the
 * SONAME without the development symlink, so this checks the versioned file
 * directly instead of relying on `-luv`. */
export function findLibuvLinkOptions(): LibuvLinkOptions | null {
    const explicit = process.env.TSC2C_LIBUV;
    const candidates = explicit
        ? [explicit]
        : [
            "/usr/lib/x86_64-linux-gnu/libuv.so.1",
            "/lib/x86_64-linux-gnu/libuv.so.1",
            "/usr/lib64/libuv.so.1",
            "/lib64/libuv.so.1",
            "/usr/local/lib/libuv.so.1",
        ];
    const standardDirs = new Set([
        "/lib",
        "/lib64",
        "/usr/lib",
        "/usr/lib64",
        "/lib/x86_64-linux-gnu",
        "/usr/lib/x86_64-linux-gnu",
    ]);
    for (const candidate of candidates) {
        if (!fsSync.existsSync(candidate)) continue;
        const dir = path.dirname(candidate);
        return { library: candidate, rpath: standardDirs.has(dir) ? undefined : dir };
    }
    return null;
}

function findNodeEmbedLinkOptions(): NodeEmbedLinkOptions | null {
    const includeDir =
        process.env.TSC2C_NODE_INCLUDE ??
        path.resolve(path.dirname(process.execPath), "..", "include", "node");
    if (!fsSync.existsSync(path.join(includeDir, "node.h"))) return null;

    const explicit = process.env.TSC2C_LIBNODE;
    if (explicit && fsSync.existsSync(explicit)) {
        return { includeDir, libnode: explicit, rpath: path.dirname(explicit) };
    }

    const roots = [
        path.resolve(path.dirname(process.execPath), ".."),
        "/usr",
        "/usr/local",
    ];
    for (const root of roots) {
        for (const libDir of [path.join(root, "lib"), path.join(root, "lib64")]) {
            try {
                const match = fsSync
                    .readdirSync(libDir)
                    .find((name) => /^libnode\.(so|dylib|a)(\.|$)/.test(name));
                if (match) {
                    return {
                        includeDir,
                        libnode: path.join(libDir, match),
                        rpath: match.endsWith(".a") ? undefined : libDir,
                    };
                }
            } catch {
                // try next lib directory
            }
        }
    }
    return null;
}

function stringSpecifierText(expr: ts.Expression): string | null {
    return staticStringExpressionText(expr);
}

function stringSpecifierTexts(expr: ts.Expression): string[] {
    return staticStringExpressionTexts(expr);
}



function addNativeAddonDiagnostics(
    node: ts.Node,
    specs: string[],
    containingFile: string,
    opts: { nativeAddons?: NativeAddonManifest },
    diagnostics: PermanentLimitDiagnostic[],
): void {
    for (const spec of specs) {
        if (isNativeAddonSpecifier(spec)) {
            if (!opts.nativeAddons || !nativeAddonPathForSpecifier(opts.nativeAddons, spec, containingFile)) {
                diagnostics.push({
                    node,
                    message:
                        "native C++ addon modules (*.node) require --native-addon-manifest allow-list entry",
                });
            }
        } else {
            const message = nativeAddonPackageMessage(spec, containingFile, opts.nativeAddons);
            if (message) diagnostics.push({ node, message });
        }
    }
}

function isModuleRequireAccess(expr: ts.Expression): boolean {
    return ts.isPropertyAccessExpression(expr) &&
        expr.name.text === "require" &&
        ts.isIdentifier(expr.expression) &&
        expr.expression.text === "module";
}

function isNativeAddonSpecifier(spec: string): boolean {
    return spec.endsWith(".node");
}

function nativeAddonPackageMessage(
    spec: string,
    containingFile: string,
    manifest: NativeAddonManifest | undefined,
): string | null {
    if (spec.startsWith("#")) {
        return nativeAddonPackageImportMessage(spec, containingFile, manifest);
    }
    if (spec.startsWith(".") || spec.startsWith("/") || spec.startsWith("node:")) {
        return null;
    }
    const packageName = packageNameFromSpecifier(spec);
    if (!packageName) return null;
    const packageRoot = findNodeModulePackage(packageName, path.dirname(containingFile));
    if (!packageRoot) return null;
    if (!packageContainsNativeAddon(packageRoot)) return null;
    if (manifest && nativeAddonPathForSpecifier(manifest, spec, containingFile)) return null;
    return `native C++ addon package '${packageName}' contains or resolves to a .node binary and requires --native-addon-manifest allow-list entry`;
}

function nativeAddonPackageImportMessage(
    spec: string,
    containingFile: string,
    manifest: NativeAddonManifest | undefined,
): string | null {
    if (manifest && nativeAddonPathForSpecifier(manifest, spec, containingFile)) return null;
    const packageRoot = findNearestPackageRoot(path.dirname(containingFile));
    if (!packageRoot) return null;
    const importsTarget = packageImportTarget(packageRoot, spec);
    if (
        !containsNativeAddonReference(importsTarget) &&
        !containsNativeAddonPackageReference(importsTarget, packageRoot)
    ) {
        return null;
    }
    return `native C++ addon package import '${spec}' resolves to a .node binary and requires --native-addon-manifest allow-list entry`;
}

function packageNameFromSpecifier(spec: string): string | null {
    const parts = spec.split("/");
    if (spec.startsWith("@")) {
        if (parts.length < 2 || !parts[0] || !parts[1]) return null;
        return `${parts[0]}/${parts[1]}`;
    }
    return parts[0] || null;
}

function findNearestPackageRoot(fromDir: string): string | null {
    let dir = path.resolve(fromDir);
    while (true) {
        const packageJson = path.join(dir, "package.json");
        if (fsSync.existsSync(packageJson) && fsSync.statSync(packageJson).isFile()) {
            return dir;
        }
        const parent = path.dirname(dir);
        if (parent === dir) return null;
        dir = parent;
    }
}

function findNodeModulePackage(
    packageName: string,
    fromDir: string,
): string | null {
    let dir = path.resolve(fromDir);
    while (true) {
        const candidate = path.join(dir, "node_modules", packageName);
        if (fsSync.existsSync(candidate) && fsSync.statSync(candidate).isDirectory()) {
            return candidate;
        }
        const parent = path.dirname(dir);
        if (parent === dir) return null;
        dir = parent;
    }
}

function packageContainsNativeAddon(packageRoot: string): boolean {
    const releaseDir = path.join(packageRoot, "build", "Release");
    try {
        if (
            fsSync.statSync(releaseDir).isDirectory() &&
            fsSync.readdirSync(releaseDir).some((name) => name.endsWith(".node"))
        ) {
            return true;
        }
    } catch {
        // no conventional native-addon build output
    }

    try {
        const raw = fsSync.readFileSync(path.join(packageRoot, "package.json"), "utf8");
        const pkg = JSON.parse(raw) as {
            main?: unknown;
            module?: unknown;
            exports?: unknown;
            imports?: unknown;
            bin?: unknown;
        };
        return [pkg.main, pkg.module, pkg.exports, pkg.imports, pkg.bin].some(
            containsNativeAddonReference,
        );
    } catch {
        return false;
    }
}

function packageImportTarget(packageRoot: string, spec: string): unknown {
    try {
        const raw = fsSync.readFileSync(path.join(packageRoot, "package.json"), "utf8");
        const pkg = JSON.parse(raw) as { imports?: unknown };
        const imports = pkg.imports;
        if (!imports || typeof imports !== "object" || Array.isArray(imports)) return undefined;
        const importMap = imports as Record<string, unknown>;
        if (Object.prototype.hasOwnProperty.call(importMap, spec)) return importMap[spec];
        for (const [key, value] of Object.entries(importMap)) {
            const star = key.indexOf("*");
            if (star < 0) continue;
            const prefix = key.slice(0, star);
            const suffix = key.slice(star + 1);
            if (spec.startsWith(prefix) && spec.endsWith(suffix)) return value;
        }
        return undefined;
    } catch {
        return undefined;
    }
}

function containsNativeAddonReference(value: unknown): boolean {
    if (typeof value === "string") return value.endsWith(".node");
    if (Array.isArray(value)) return value.some(containsNativeAddonReference);
    if (value && typeof value === "object") {
        return Object.values(value).some(containsNativeAddonReference);
    }
    return false;
}

function containsNativeAddonPackageReference(value: unknown, packageRoot: string): boolean {
    if (typeof value === "string") {
        if (value.startsWith(".") || value.startsWith("/") || value.startsWith("#") || value.startsWith("node:")) {
            return false;
        }
        const packageName = packageNameFromSpecifier(value);
        if (!packageName) return false;
        const targetRoot = findNodeModulePackage(packageName, path.dirname(packageRoot));
        return targetRoot ? packageContainsNativeAddon(targetRoot) : false;
    }
    if (Array.isArray(value)) {
        return value.some((entry) => containsNativeAddonPackageReference(entry, packageRoot));
    }
    if (value && typeof value === "object") {
        return Object.values(value).some((entry) => containsNativeAddonPackageReference(entry, packageRoot));
    }
    return false;
}

export async function compile(opts: CompileOptions): Promise<CompileResult> {
    const writeDiagnostic = opts.diagnosticWriter ?? ((message: string) => process.stderr.write(message));
    setSourceAnalysisWarningWriter(writeDiagnostic);
    try {
        return await compileWithDiagnostics(opts, writeDiagnostic);
    } catch (error) {
        // RegExp literals cannot be admitted without the validator: fail
        // closed with an environment diagnostic rather than a SyntaxError.
        if (!(error instanceof RegExpValidatorUnavailableError)) throw error;
        writeDiagnostic(`tsc2c: ${error.message}\n`);
        return { exitCode: 3, buildDir: opts.buildDir ?? "", mainC: "" };
    } finally {
        setSourceAnalysisWarningWriter(undefined);
    }
}

async function compileWithDiagnostics(opts: CompileOptions, writeDiagnostic: (message: string) => void): Promise<CompileResult> {
    const dispatchMode = opts.dispatch ?? "threaded";
    if (dispatchMode !== "threaded" && dispatchMode !== "serial") {
        writeDiagnostic(`tsc2c: unsupported dispatch mode: ${dispatchMode}\n`);
        return { exitCode: 3, buildDir: opts.buildDir ?? "", mainC: "" };
    }
    let netPolicy: NetPolicy | null;
    try {
        netPolicy = parseNetPolicy(opts.allowNet);
    } catch (error) {
        if (!(error instanceof NetPolicyError)) throw error;
        writeDiagnostic(`tsc2c: ${error.message}\n`);
        return { exitCode: 2, buildDir: opts.buildDir ?? "", mainC: "" };
    }
    const pkg = resolvePackageRoot();
    const buildDir =
        opts.buildDir ?? (await fs.mkdtemp(path.join(os.tmpdir(), "tsc2c-")));
    if (opts.verbose) console.error(`[tsc2c] build dir: ${buildDir}`);
    await fs.mkdir(buildDir, { recursive: true });
    let nativeAddons: NativeAddonManifest;
    let dynamicRequires: DynamicRequireManifest;
    let runtimeCode: RuntimeCodeManifest;
    try {
        nativeAddons = await loadNativeAddonManifest(opts.nativeAddonManifest);
        dynamicRequires = await loadDynamicRequireManifest(opts.dynamicRequireManifest);
        runtimeCode = await loadRuntimeCodeManifest(opts.runtimeCodeManifest);
    } catch (e) {
        writeDiagnostic(`tsc2c: ${(e as Error).message}\n`);
        return { exitCode: 3, buildDir, mainC: "" };
    }
    let usesNodeEmbed = !!opts.unsafeEval || nativeAddonManifestHasEntries(nativeAddons);

    let checkerOverflowReported = false;
    const checkerOverflow = (location: ts.Node | undefined): void => {
        if (checkerOverflowReported) return;
        checkerOverflowReported = true;
        const file = location?.getSourceFile();
        const position = file && location ? file.getLineAndCharacterOfPosition(location.getStart(file)) : undefined;
        writeDiagnostic(`tsc2c: warning: the TypeScript checker exhausted its stack${file && position ? ` at ${file.fileName}:${position.line + 1}:${position.character + 1}` : ""}; the query answers with the unknown type\n`);
    };
    // The specifier proof of a Test262 test builds its own program; the
    // harness scripts and host module files take part in it.
    if (opts.test262Observation) registerProofCompanionRoots(opts.test262Observation.testEntry, opts.test262Observation.setupEntries);
    const programOptions = {
        entry: opts.entry,
        packageRoot: pkg,
        retainModuleFailures:true,
        onCheckerOverflow: checkerOverflow,
        additionalRoots: opts.additionalRoots,
        moduleRoots: opts.moduleRoots,
        isolatedScriptRoots: opts.isolatedScriptRoots,
        initializationEntries: opts.initializationEntries,
        ignoreCheckJsDirectiveRoots: opts.ignoreCheckJsDirectiveRoots,
        dynamicRequires,
        customConditions: opts.customConditions,
    };
    const functionEntries = new Map<string, FunctionConstructorEntry>();
    const evalEntries = new Map<string, EvalSourceRequest & { entry: string | null }>();
    const rejectedEvalRoots = new Set<string>();
    for (const kind of ["script", "direct", "indirect", "agent"] as const) {
        const entries = kind === "agent" ? opts.test262Observation?.agentEntries : kind === "script" ? opts.test262Observation?.evalScriptEntries :
            kind === "direct" ? opts.test262Observation?.directEvalEntries : opts.test262Observation?.indirectEvalEntries;
        for (const entry of entries ?? []) {
            const request = evalSourceRequest(kind, entry.source, "strictCaller" in entry ? entry.strictCaller as boolean : false, entry.domain,
                "context" in entry && typeof entry.context === "number" ? entry.context : 0);
            if (kind === "direct" && entry.entry) setEvalSourceContext(entry.entry, request.context);
            // Eval code shares its caller's Script or Module; a new Script
            // ($262.evalScript, an agent) is its own referrer.
            if ((kind === "direct" || kind === "indirect") && entry.entry) addEvalSourceEntry(entry.entry);
            const admitted=evalSourceIsValid(request);
            if(!admitted && entry.entry)rejectedEvalRoots.add(path.resolve(entry.entry));
            evalEntries.set(evalSourceKey(request), { ...request, entry: admitted ? entry.entry : null });
        }
    }
    /** Records a Function constructor source; true when it adds a root. */
    const admitFunctionSource = async (source: FunctionConstructorSource): Promise<boolean> => {
        const key = functionConstructorSourceKey(source);
        if (functionEntries.has(key)) return false;
        let entry: string | null = null;
        if (functionConstructorSourceIsValid(source)) {
            entry = path.join(buildDir, `function-source-${createHash("sha256").update(key).digest("hex")}.js`);
            addEvalSourceEntry(entry);
            // Source strings are ECMAScript UTF-16 sequences, including
            // isolated surrogates. TypeScript's BOM-aware source reader
            // preserves them; UTF-8 fs encoding would replace those units.
            await fs.writeFile(entry, Buffer.from("\ufeff" + functionConstructorExpressionSource(source), "utf16le"));
        }
        functionEntries.set(key, { ...source, entry });
        return entry !== null;
    };
    // The source discovery below always returns the manifest's sources (the
    // empty function and the runtime-code manifest's), so admitting them
    // before the first build gives the first analysis the program it would
    // otherwise rebuild for them, instead of solving the graph twice.
    const manifestFunctionSources: FunctionConstructorSource[] = [{ parameters: "", body: "" }, ...runtimeCode.functions];
    const manifestFunctionKeys = new Set(runtimeCode.functions.map(functionConstructorSourceKey));
    for (const source of manifestFunctionSources) {
        await admitFunctionSource(source);
        const entry = functionEntries.get(functionConstructorSourceKey(source))!.entry;
        if (entry && manifestFunctionKeys.has(functionConstructorSourceKey(source))) addEvalSourceReferrer(entry, null);
    }
    const manifestFunctionRoots = [...functionEntries.values()].flatMap(source => source.entry ? [source.entry] : []);
    programOptions.additionalRoots=[...(programOptions.additionalRoots??[]),...manifestFunctionRoots].filter(file=>!rejectedEvalRoots.has(path.resolve(file)));
    programOptions.isolatedScriptRoots=[...(programOptions.isolatedScriptRoots??[]),...manifestFunctionRoots].filter(file=>!rejectedEvalRoots.has(path.resolve(file)));
    let built = buildProgram(programOptions);
    let sourceEval: SourceEvalPlan | undefined = evalEntries.size ? opts.test262Observation : undefined;
    let unresolvedCalls: readonly ts.Node[] = [];
    const refreshEvalPlan = (): SourceEvalPlan => ({
        unresolvedCalls,
        agentEntries: [...evalEntries.values()].filter(e => e.kind === "agent"),
        evalScriptEntries: [...evalEntries.values()].filter(e => e.kind === "script"),
        directEvalEntries: [...evalEntries.values()].filter(e => e.kind === "direct"),
        indirectEvalEntries: [...evalEntries.values()].filter(e => e.kind === "indirect"),
    });
    // Close the finite source graph transitively. Every admitted body goes
    // through the same JS parser/binder and ordinary function lowering.
    for (;;) {
        let addedRoot = false;
        const graphEntries = { host:opts.test262Observation?"test262" as const:"runtime" as const, roots:opts.initializationEntries??[opts.entry],functions: [...functionEntries.values()], evaluations: [...evalEntries.values()] };
        const strictContexts = new Map([...evalEntries.values()].flatMap(entry => entry.entry ? [[path.resolve(entry.entry), entry.strict] as const] : []));
        const evaluation = evaluationSourceRequests(built.program, graphEntries, strictContexts);
        unresolvedCalls = evaluation.unresolved.map(invocation => invocation.node);
        if (evaluation.hasEvaluations) sourceEval = refreshEvalPlan();
        const manifestRequests = runtimeCode.eval.flatMap(({source}) => [
            evalSourceRequest("direct", source, false), evalSourceRequest("direct", source, true), evalSourceRequest("indirect", source),
        ]);
        const manifestKeys = new Set(manifestRequests.map(evalSourceKey));
        for (const request of [...evaluation.requests, ...manifestRequests]) {
            const key = evalSourceKey(request);
            if (!evalEntries.has(key)) {
                let entry: string | null = null;
                if (evalSourceIsValid(request)) {
                    entry = path.join(buildDir, `eval-source-${createHash("sha256").update(key).digest("hex")}.js`);
                    if (request.kind === "direct") setEvalSourceContext(entry, request.context);
                    if (request.kind === "direct" || request.kind === "indirect") addEvalSourceEntry(entry);
                    if (request.family) setEvalSourceFamilyClass(entry, request.family);
                    await fs.writeFile(entry, Buffer.from("\ufeff" + request.source, "utf16le"));
                    addedRoot = true;
                }
                evalEntries.set(key, { ...request, entry });
            }
            // A new referrer changes where the entry's ImportCalls resolve, so
            // the module graph is rebuilt like for a new root (only text that
            // can hold an ImportCall needs it).
            const entry = evalEntries.get(key)!.entry;
            if (entry && (request.kind === "direct" || request.kind === "indirect")) {
                let changed = false;
                for (const referrer of evaluation.referrers.get(key) ?? []) changed = addEvalSourceReferrer(entry, referrer) || changed;
                if (manifestKeys.has(key)) changed = addEvalSourceReferrer(entry, null) || changed;
                if (changed && request.source.includes("import")) addedRoot = true;
            }
        }
        if (sourceEval) sourceEval = refreshEvalPlan();
        const functionReferrers = new Map<string, Set<string>>();
        const sources = finiteFunctionConstructorSources(built.program, manifestFunctionSources, { host:opts.test262Observation?"test262" as const:"runtime" as const, roots:opts.initializationEntries??[opts.entry],functions: [...functionEntries.values()], evaluations: [...evalEntries.values()] }, functionReferrers);
        for (const source of sources) {
            const key = functionConstructorSourceKey(source);
            if (await admitFunctionSource(source)) addedRoot = true;
            // A created function's [[ScriptOrModule]] is its creator's.
            const entry = functionEntries.get(key)!.entry;
            if (entry) {
                let changed = false;
                for (const referrer of functionReferrers.get(key) ?? []) changed = addEvalSourceReferrer(entry, referrer) || changed;
                if (manifestFunctionKeys.has(key)) changed = addEvalSourceReferrer(entry, null) || changed;
                if (changed && functionConstructorExpressionSource(source).includes("import")) addedRoot = true;
            }
        }
        if (!addedRoot) break;
        const roots = [...functionEntries.values(), ...evalEntries.values()].flatMap(source => source.entry ? [source.entry] : []);
        built = buildProgram({ ...programOptions,
            additionalRoots: [...(programOptions.additionalRoots ?? []), ...roots],
            isolatedScriptRoots: [...(programOptions.isolatedScriptRoots ?? []), ...roots],
        });
    }
    const unsafeEvalRequired = !!opts.unsafeEval && (!sourceEval || !!sourceEval.unresolvedCalls?.length ||
        sourceConstructorInvocations(built.program, { roots: opts.initializationEntries ?? [opts.entry], functions: [...functionEntries.values()], evaluations: [...evalEntries.values()] })
            .some(invocation => invocation.choices === null));
    usesNodeEmbed = unsafeEvalRequired || nativeAddonManifestHasEntries(nativeAddons);
    const { program, checker, entrySourceFile, libCoreDts } = built;
    const staticSemanticsFailures = [
        ...program.getSourceFiles().filter(file => !file.isDeclarationFile && !/\.json$/i.test(file.fileName))
            .flatMap(file => { const directEval = sourceEval?.directEvalEntries?.some(entry => entry.entry && path.resolve(entry.entry) === path.resolve(file.fileName));
                const failure = earlyPrivateStaticSemanticsFailure(file, !!directEval); return failure ? [failure] : []; }),
        ...controlStaticSemanticsDiagnostics(program),
        // The Script goal: initialization entries the program keeps as
        // global Scripts (not CommonJS wrappers), $262.evalScript sources and
        // agent Scripts, as the emitter selects them.
        ...functionStaticSemanticsDiagnostics(program, new Set([
            ...program.getSourceFiles().filter(file => ecmaParseGoal(file) === "script" && sourceUnitFormat(file) !== "commonjs" &&
                (opts.initializationEntries ?? [opts.entry]).some(entry => path.resolve(entry) === path.resolve(file.fileName))).map(file => path.resolve(file.fileName)),
            ...[...(sourceEval?.evalScriptEntries ?? []), ...(sourceEval?.agentEntries ?? [])].flatMap(entry => entry.entry ? [path.resolve(entry.entry)] : []),
        ])),
        ...regExpStaticSemanticsDiagnostics(program),
        ...moduleStaticSemanticsDiagnostics(program, opts.moduleRoots),
    ];
    if (staticSemanticsFailures.length > 0) {
        for (const failure of staticSemanticsFailures) {
            const sourceFile = failure.node.getSourceFile();
            const location = sourceFile.getLineAndCharacterOfPosition(
                Math.max(0, failure.node.getStart(sourceFile)),
            );
            writeDiagnostic(
                `${sourceFile.fileName}:${location.line + 1}:${location.character + 1}: ${failure.message}\n`,
            );
        }
        return { exitCode: 2, buildDir, mainC: "" };
    }
    const permanent = permanentLimitDiagnostics(program, libCoreDts, {
        unsafeEval: opts.unsafeEval,
        nativeAddons,
        dynamicRequires,
        runtimeCode,
        test262Observation: opts.test262Observation,
        sourceEval,
        functionEntries: [...functionEntries.values()],
        sourceRoots: opts.initializationEntries ?? [opts.entry],
    });
    if (permanent.length > 0) {
        for (const d of permanent) {
            writeDiagnostic(
                formatUnsupported(
                    new UnsupportedError(d.node, d.message),
                    d.node.getSourceFile(),
                ) + "\n",
            );
        }
        return { exitCode: 3, buildDir, mainC: "" };
    }

    const graph = buildModuleGraph(program, libCoreDts, entrySourceFile.fileName, {
        dynamicRequires,
        initializationEntries: opts.initializationEntries,
    });
    const loadFailures=moduleLoadFailures(graph);
    for(const id of graph.initializationModuleIds){const failure=loadFailures.get(id);if(!failure)continue;
        const location=failure.source.getLineAndCharacterOfPosition(Math.max(0,failure.node.getStart(failure.source)));
        writeDiagnostic(`${failure.source.fileName}:${location.line+1}:${location.character+1}: ${failure.message}\n`);
        return {exitCode:2,buildDir,mainC:""};
    }
    const failedFiles=new Set([...loadFailures.keys()].map(id=>graph.modules.get(id)!.fileName));
    const pre = preEmitDiagnostics(program, checkerOverflow).filter(diagnostic=>!diagnostic.file||!failedFiles.has(diagnostic.file.fileName));
    if (pre.length > 0) {
        writeDiagnostic(formatTsDiagnostics(pre));
        return { exitCode: 2, buildDir, mainC: "" };
    }

    if (opts.verbose) {
        console.error(
            `[tsc2c] modules: ${[...graph.modules.keys()].join(", ")}`,
        );
        console.error(`[tsc2c] topo: ${graph.topoOrder.join(" -> ")}`);
    }

    const { mainC, diagnostics, usesDispatch, usesLibuv } = emitProgram(graph, checker, {
        nativeAddons,
        dynamicRequires,
        runtimeCode,
        functionEntries: [...functionEntries.values()],
        unsafeEval: unsafeEvalRequired,
        test262Observation: opts.test262Observation,
        sourceEval,
    });
    if (diagnostics.length > 0) {
        for (const d of diagnostics) writeDiagnostic(d + "\n");
        return { exitCode: 3, buildDir, mainC: "" };
    }
    if (netPolicy && usesNodeEmbed) {
        // The embedded Node bridge opens sockets through libnode, outside the
        // runtime's policy chokepoint, so the combination cannot be enforced.
        writeDiagnostic("tsc2c: --allow-net cannot be combined with the embedded Node bridge (--unsafe-eval or native addons)\n");
        return { exitCode: 3, buildDir, mainC };
    }
    const libuv = usesLibuv ? findLibuvLinkOptions() : null;
    if (usesLibuv && !libuv) {
        writeDiagnostic(
            "tsc2c: this program uses a libuv-backed fs.promises subset, but libuv was not found.\n" +
            "tsc2c: install libuv or set TSC2C_LIBUV to an installed libuv shared library.\n",
        );
        if (opts.buildDir === undefined) fsSync.rmSync(buildDir, { recursive: true, force: true });
        return { exitCode: 3, buildDir, mainC };
    }
    const mainPath = path.join(buildDir, "main.c");
    await fs.writeFile(mainPath, tierLargeFunctions(mainC), "utf8");
    const netPolicyPath = path.join(buildDir, "tsc_net_policy.c");
    await fs.writeFile(netPolicyPath, emitNetPolicyC(netPolicy), "utf8");
    if (opts.verbose) console.error(`[tsc2c] wrote ${mainPath}`);

    const runtimeSrc = path.join(pkg, "runtime");
    const runtimeSources = [
        ...RUNTIME_SOURCES,
        ...(usesNodeEmbed ? NODE_EMBED_RUNTIME_SOURCES : []),
        ...(usesDispatch ? DISPATCH_RUNTIME_SOURCES : []),
        ...TEST262_RUNTIME_SOURCES,
    ];
    for (const f of runtimeSources) {
        await fs.copyFile(path.join(runtimeSrc, f), path.join(buildDir, f));
    }
    for (const f of RUNTIME_HEADERS) {
        await fs.copyFile(path.join(runtimeSrc, f), path.join(buildDir, f));
    }

    if (opts.emitCOnly) {
        if (opts.verbose) console.error(`[tsc2c] --emit-c-only: skipping gcc.`);
        return { exitCode: 0, buildDir, mainC };
    }

    const dispatchLink = usesDispatch && dispatchMode === "threaded" ? findDispatchLinkOptions() : null;
    if (usesDispatch && dispatchMode === "threaded" && !dispatchLink) {
        writeDiagnostic(
            "tsc2c: this program uses the dispatch API, which requires libdispatch (swift-corelibs-libdispatch).\n" +
            "tsc2c: install it (build https://github.com/swiftlang/swift-corelibs-libdispatch with clang+cmake,\n" +
            "tsc2c: then `ninja install`), or point TSC2C_LIBDISPATCH_PREFIX at an install prefix containing\n" +
            "tsc2c: include/dispatch/dispatch.h and lib/libdispatch.so.\n",
        );
        if (opts.buildDir === undefined) fsSync.rmSync(buildDir, { recursive: true, force: true });
        return { exitCode: 3, buildDir, mainC };
    }
    const nodeEmbed = usesNodeEmbed ? findNodeEmbedLinkOptions() : null;
    if (usesNodeEmbed && !nodeEmbed) {
        writeDiagnostic(
            "tsc2c: embedded Node bridge requires link inputs; set TSC2C_LIBNODE to libnode.so/libnode.a and optionally TSC2C_NODE_INCLUDE to Node headers\n",
        );
        if (opts.buildDir === undefined) fsSync.rmSync(buildDir, { recursive: true, force: true });
        return { exitCode: 3, buildDir, mainC };
    }
    const baseLibs = opts.noGc
        ? ["m", "resolv", "ssl", "crypto", "icui18n", "icuuc", "icudata", "gmp"]
        : ["gc", "m", "resolv", "ssl", "crypto", "icui18n", "icuuc", "icudata", "gmp"];
    const libs = baseLibs;
    const cc = await invokeCc({
        sources: [mainPath, netPolicyPath, ...runtimeSources.map((f) => path.join(buildDir, f))],
        output: opts.output,
        includeDirs: nodeEmbed ? [buildDir, nodeEmbed.includeDir] : [buildDir],
        libs,
        extraFlags: [
            ...(opts.noGc ? ["-DTSC_NO_GC"] : []),
            ...(unsafeEvalRequired ? ["-DTSC_UNSAFE_EVAL"] : []),
            ...(usesNodeEmbed ? ["-DTSC_HAS_LIBNODE"] : []),
            ...(usesLibuv ? ["-DTSC_HAS_LIBUV"] : []),
            ...(usesDispatch && dispatchMode === "serial" ? ["-DTSC_DISPATCH_SERIAL"] : []),
            ...(!dispatchLink && sourceEval?.agentEntries?.length ? ["-DTSC_THREADS", "-DGC_THREADS=1", "-pthread"] : []),
            ...(dispatchLink ? ["-DTSC_THREADS", "-DGC_THREADS=1", "-pthread", `-I${dispatchLink.includeDir}`] : []),
        ],
        linkFlags: [
            ...(dispatchLink
                ? [`-L${dispatchLink.libDir}`, "-ldispatch", `-Wl,-rpath,${dispatchLink.libDir}`]
                : []),
            ...(nodeEmbed
                ? [nodeEmbed.libnode, ...(nodeEmbed.rpath ? [`-Wl,-rpath,${nodeEmbed.rpath}`] : [])]
                : []),
            ...(libuv
                ? [libuv.library, ...(libuv.rpath ? [`-Wl,-rpath,${libuv.rpath}`] : [])]
                : []),
        ],
        release: !!opts.release,
        verbose: !!opts.verbose,
        stderrWriter: writeDiagnostic,
    });
    if (cc.exitCode !== 0) {
        writeDiagnostic(`tsc2c: gcc exited ${cc.exitCode}\n`);
        if (opts.buildDir === undefined) fsSync.rmSync(buildDir, { recursive: true, force: true });
        return { exitCode: cc.exitCode, buildDir, mainC };
    }
    if (opts.verbose) console.error(`[tsc2c] wrote ${opts.output}`);
    if (opts.buildDir === undefined) fsSync.rmSync(buildDir, { recursive: true, force: true });
    return { exitCode: 0, buildDir, mainC };
}
