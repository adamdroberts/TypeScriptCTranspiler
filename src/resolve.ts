import ts from "typescript";
import { literalPropertyKey } from "./ecmascript-source";
import {moduleNamespaceBinding,resolveModuleExport} from "./module-export-resolution";
import {sourceModuleFailure,moduleSourceOriginal,moduleLinkRecord,resolvesToTypeExport,type ModuleSourceFailure} from "./module-source-record";
import * as path from "node:path";
import { sourceUnitFileName } from "./program";
import { mangleQualifiedIdent } from "./emit/mangle";
import {
    commonJsRequireSpecifierArgument,
    filterSpecifiersByStaticAffix,
    isCommonJsRequireCallee,
    requireCallSpecifier as staticRequireCallSpecifier,
    requireCallSpecifiers as staticRequireCallSpecifiers,
} from "./module-specifiers";
import {
    dynamicRequireManifestHasEntries,
    dynamicRequireSpecifiersForFile,
    type DynamicRequireManifest,
} from "./dynamic-require";
import { resolveCommonJsRequireModuleName } from "./commonjs-resolve";
import { recordTypeScriptImportElision,typeScriptElided } from "./typescript-import-elision";
import { dynamicImportReferrer } from "./eval-context";
import {
    dynamicImportCalls,
    dynamicImportSpecifiersFromCall,
    type ModuleRequest,
    moduleRequestFromDeclaration,
    moduleRequestKey,
    staticModuleRequestResolutionError,
} from "./module-request";

export interface ModuleInfo {
    sf: ts.SourceFile;
    sourceFailure?: ModuleSourceFailure;
    linkFailure?: ModuleSourceFailure;
    moduleId: string;
    /** moduleIds this module imports from (direct deps). */
    imports: string[];
    /** Canonical ECMA-262 ModuleRequest Records in first-occurrence order. */
    moduleRequests: ModuleRequest[];
    /** Canonical ModuleRequest identity to resolved module id. */
    resolvedModuleRequests: Map<string, string>;
    /** Finite canonical ImportCall target specifiers; not startup dependencies. */
    dynamicModuleSpecifiers: string[];
    /** Dynamic target specifier to resolved module id. */
    resolvedDynamicSpecifiers: Map<string, string>;
    /** Literal module specifier to resolved module id for CommonJS require edges. */
    resolvedRequireSpecifiers: Map<string, string>;
    /** absolute filename (same as sf.fileName, cached for readability). */
    fileName: string;
}

export interface ModuleGraph {
    modules: Map<string, ModuleInfo>;
    emitOrder: string[];
    topoOrder: string[];
    entryModuleId: string;
    initializationModuleIds: string[];
    fileToModuleId: Map<string, string>;
}

/** Build a module id from a file path relative to `rootDir`. */
export function moduleIdOf(fileName: string, rootDir: string): string {
    const relative = path.relative(rootDir,fileName);
    return "m_" + mangleQualifiedIdent(relative.split(path.sep));
}

/** Is this file a declaration (.d.ts) or our lib shim we should skip? */
function isEmittable(sf: ts.SourceFile, libCoreDts: string): boolean {
    if (sf.isDeclarationFile) return false;
    if (sf.fileName === libCoreDts) return false;
    return true;
}

export function buildModuleGraph(
    program: ts.Program,
    libCoreDts: string,
    entry: string,
    options_: {
        dynamicRequires?: DynamicRequireManifest;
        staticRequestsOnly?: boolean;
        /** Ordered independent Script/Module roots evaluated in one program. */
        initializationEntries?: readonly string[];
    } = {},
): ModuleGraph {
    // TypeScript's import elision settles before any module edge or link
    // record is read: an elided declaration requests no module.
    recordTypeScriptImportElision(program);
    const modules = new Map<string, ModuleInfo>();
    const fileToModuleId = new Map<string, string>();
    const entryDir = path.dirname(entry);

    for (const sf of program.getSourceFiles()) {
        if (!isEmittable(sf, libCoreDts)) continue;
        const id = moduleIdOf(sf.fileName, entryDir);
        if (modules.has(id)) {
            throw new Error(
                `module id collision: ${id} between ${modules.get(id)!.fileName} and ${sf.fileName}`,
            );
        }
        modules.set(id, {
            sf,
            sourceFailure:sourceModuleFailure(sf),
            moduleId: id,
            imports: [],
            moduleRequests: [],
            resolvedModuleRequests: new Map(),
            dynamicModuleSpecifiers: [],
            resolvedDynamicSpecifiers: new Map(),
            resolvedRequireSpecifiers: new Map(),
            fileName: sf.fileName,
        });
        fileToModuleId.set(sf.fileName, id);
    }

    // Static requests settle before body discovery: a failed load cannot
    // evaluate a body, discover its calls, or lower its declarations.
    const options = program.getCompilerOptions();
    for(const [id,info]of modules){
        if(info.sourceFailure)continue;
        const requests=new Map<string,ModuleRequest>();
        for(const statement of moduleSourceOriginal(info.sf).statements){
            if(!ts.isImportDeclaration(statement)&&!ts.isExportDeclaration(statement)||isTypeOnlyModuleEdge(statement)||typeScriptElided(statement))continue;
            const parsed=moduleRequestFromDeclaration(statement);
            // An invalid request (duplicate attribute key, non-string value)
            // is the module's early SyntaxError, reported by its source
            // record and the compile diagnostics; it resolves nothing.
            if(!parsed?.request)continue;
            const key=moduleRequestKey(parsed.request),request=requests.get(key)??parsed.request;requests.set(key,request);
            const resolved=ts.resolveModuleName(request.specifier,info.fileName,options,ts.sys).resolvedModule;
            const dependency=resolved?fileToModuleId.get(sourceUnitFileName(program,resolved.resolvedFileName,"module")):undefined;
            if(!resolved||!dependency)continue;
            const error=staticModuleRequestResolutionError(request,resolved.resolvedFileName);
            if(error)throw new Error(`${info.fileName}: ${error} for ${JSON.stringify(request.specifier)}`);
            info.resolvedModuleRequests.set(key,dependency);
            if(dependency!==id&&!info.imports.includes(dependency))info.imports.push(dependency);
        }
        info.moduleRequests.push(...requests.values());
    }
    const provisional:ModuleGraph={modules,fileToModuleId,emitOrder:[],topoOrder:[],entryModuleId:"",initializationModuleIds:[]};
    const failed=moduleLoadFailures(provisional);
    const records=new Map([...modules].map(([id,info])=>[id,moduleLinkRecord(info.sf,id)]));
    const imported=(record:ReturnType<typeof moduleLinkRecord>,request:ModuleRequest)=>{
        const target=modules.get(record.path)!.resolvedModuleRequests.get(moduleRequestKey(request));return target?records.get(target)??null:null;
    };
    for(const [id,info]of modules){
        if(failed.has(id))continue;
        const record=records.get(id)!,failure=(message:string)=>{info.linkFailure={node:moduleSourceOriginal(info.sf),source:moduleSourceOriginal(info.sf),message};};
        for(const [name,entry]of record.indirectExports){
            if(!info.resolvedModuleRequests.has(moduleRequestKey(entry.moduleRequest))&&!entry.moduleRequest.specifier.startsWith('.'))continue;
            const resolution=resolveModuleExport(record,name,imported);
            if(resolution===null||resolution==='ambiguous'){failure(`cannot resolve indirect export ${JSON.stringify(name)}`);break;}
        }
        if(info.linkFailure)continue;
        for(const entry of record.imports){
            if(entry.importName===moduleNamespaceBinding)continue;
            const target=imported(record,entry.moduleRequest);
            if(!target&&!entry.moduleRequest.specifier.startsWith('.'))continue;
            const resolution=target?resolveModuleExport(target,entry.importName,imported):null;
            // An import that names only a type is elided (directly or through
            // `export *`), as Bun does; a named re-export `export { T } from`
            // of a type stays a link error there, as in Bun and Node.
            if(resolution===null&&target&&resolvesToTypeExport(target,entry.importName,imported))continue;
            if(resolution===null||resolution==='ambiguous'){failure(`cannot resolve imported binding ${JSON.stringify(entry.importName)}`);break;}
        }
    }
    const unavailable=moduleLoadFailures(provisional);
    for(const [id,info]of modules){
        if(options_.staticRequestsOnly||unavailable.has(id))continue;
        const moduleAliases=commonJsModuleAliases(info.sf),requireAliases=commonJsRequireAliases(info.sf,moduleAliases),dynamicSpecifiers=new Set<string>();
        const importReferrer=dynamicImportReferrer(info.fileName);
        for(const statement of info.sf.statements){
            for(const call of dynamicImportCalls(statement)){
                const parsed=dynamicImportSpecifiersFromCall(call);
                for(const specifier of parsed?.specifiers??[]){
                    dynamicSpecifiers.add(specifier);
                    const resolved=importReferrer===null?undefined:ts.resolveModuleName(specifier,importReferrer,options,ts.sys).resolvedModule;
                    const dependency=resolved?fileToModuleId.get(sourceUnitFileName(program,resolved.resolvedFileName,"module")):undefined;
                    if(dependency)info.resolvedDynamicSpecifiers.set(specifier,dependency);
                }
            }
            for(const specifier of staticRequireSpecifiers(statement,requireAliases,moduleAliases,options_.dynamicRequires,info.fileName)){
                const resolved=resolveCommonJsRequireModuleName(specifier,info.fileName,options),dependency=resolved?fileToModuleId.get(resolved):undefined;
                if(dependency){info.resolvedRequireSpecifiers.set(specifier,dependency);if(dependency!==id&&!info.imports.includes(dependency))info.imports.push(dependency);}
            }
        }
        info.dynamicModuleSpecifiers.push(...dynamicSpecifiers);
    }

    const entryModuleId = fileToModuleId.get(entry);
    if (!entryModuleId) {
        throw new Error(`entry not found in module graph: ${entry}`);
    }

    // DFS topological sort: deps first, entry last.  Explicit frames make the
    // graph algorithm independent of dependency depth while preserving the
    // source-order back-edge behavior required by cyclic Module evaluation.
    const topo: string[] = [];
    const visited = new Set<string>();
    const initializationEntries = options_.initializationEntries ?? [entry];
    const seenInitializationEntries = new Set<string>();
    const initializationModuleIds: string[] = [];
    for (const initializationEntry of initializationEntries) {
        const absolute = path.resolve(initializationEntry);
        if (seenInitializationEntries.has(absolute)) {
            throw new Error(`duplicate initialization entry: ${initializationEntry}`);
        }
        seenInitializationEntries.add(absolute);
        const rootId = fileToModuleId.get(absolute);
        if (!rootId) throw new Error(`initialization entry not found in module graph: ${initializationEntry}`);
        initializationModuleIds.push(rootId);
        if (visited.has(rootId)) continue;
        const active = new Set<string>([rootId]);
        const frames: Array<{ readonly id: string; next: number }> = [{ id: rootId, next: 0 }];
        while (frames.length > 0) {
            const frame = frames[frames.length - 1]!;
            const dependencies = modules.get(frame.id)?.imports ?? [];
            if (frame.next < dependencies.length) {
                const dependency = dependencies[frame.next++]!;
                if (visited.has(dependency) || active.has(dependency)) continue;
                active.add(dependency);
                frames.push({ id: dependency, next: 0 });
                continue;
            }
            frames.pop();
            active.delete(frame.id);
            if (visited.has(frame.id)) continue;
            visited.add(frame.id);
            topo.push(frame.id);
        }
    }

    return { modules, emitOrder: [...modules.keys()], topoOrder: topo, entryModuleId, initializationModuleIds, fileToModuleId };
}

function isTypeOnlyModuleEdge(stmt: ts.ImportDeclaration | ts.ExportDeclaration): boolean {
    if (ts.isImportDeclaration(stmt)) return stmt.importClause?.isTypeOnly === true;
    return stmt.isTypeOnly === true;
}

function staticRequireSpecifiers(
    stmt: ts.Statement,
    requireAliases: Set<string>,
    moduleAliases: Set<string>,
    dynamicRequires: DynamicRequireManifest | undefined,
    fileName: string,
): string[] {
    const specs: string[] = [];
    const visit = (
        node: ts.Node,
        activeRequireAliases: Set<string>,
        activeModuleAliases: Set<string>,
    ): void => {
        const nodeSpecs = ts.isExpression(node)
            ? requireCallSpecifiers(node, activeRequireAliases, activeModuleAliases)
            : null;
        if (nodeSpecs) {
            if (nodeSpecs.length > 0) {
                specs.push(...nodeSpecs);
            } else if (dynamicRequires && dynamicRequireManifestHasEntries(dynamicRequires)) {
                let fileSpecs = dynamicRequireSpecifiersForFile(dynamicRequires, fileName);
                if (ts.isCallExpression(node)) {
                    const specifierArg = commonJsRequireSpecifierArgument(
                        node,
                        activeRequireAliases,
                        activeModuleAliases,
                    );
                    if (specifierArg) fileSpecs = filterSpecifiersByStaticAffix(fileSpecs, specifierArg);
                }
                specs.push(...fileSpecs);
            }
        }
        if (ts.isCallExpression(node)) {
            const factoryScoped = commonJsFactoryWrapperScopedAliases(node, activeRequireAliases, activeModuleAliases);
            if (factoryScoped) {
                for (const arg of node.arguments) {
                    if (arg !== factoryScoped.factoryArgument) visit(arg, activeRequireAliases, activeModuleAliases);
                }
                const body = factoryScoped.fn.body;
                if (!body) return;
                if (ts.isBlock(body)) {
                    for (const child of body.statements) {
                        visit(child, factoryScoped.requireAliases, factoryScoped.moduleAliases);
                    }
                } else {
                    visit(body, factoryScoped.requireAliases, factoryScoped.moduleAliases);
                }
                return;
            }
            const directFactoryScoped = commonJsDirectFactoryScopedAliases(node, activeRequireAliases, activeModuleAliases);
            if (directFactoryScoped) {
                for (const arg of node.arguments) visit(arg, activeRequireAliases, activeModuleAliases);
                if (!directFactoryScoped.fn.body) return;
                if (ts.isBlock(directFactoryScoped.fn.body)) {
                    for (const child of directFactoryScoped.fn.body.statements) {
                        visit(child, directFactoryScoped.requireAliases, directFactoryScoped.moduleAliases);
                    }
                } else {
                    visit(directFactoryScoped.fn.body, directFactoryScoped.requireAliases, directFactoryScoped.moduleAliases);
                }
                return;
            }
            const scoped = commonJsIifeScopedAliases(node, activeRequireAliases, activeModuleAliases);
            if (scoped) {
                for (const arg of node.arguments) visit(arg, activeRequireAliases, activeModuleAliases);
                if (ts.isBlock(scoped.fn.body)) {
                    for (const child of scoped.fn.body.statements) {
                        visit(child, scoped.requireAliases, scoped.moduleAliases);
                    }
                } else {
                    visit(scoped.fn.body, scoped.requireAliases, scoped.moduleAliases);
                }
                return;
            }
        }
        ts.forEachChild(node, (child) => visit(child, activeRequireAliases, activeModuleAliases));
    };
    visit(stmt, requireAliases, moduleAliases);
    return specs;
}

function commonJsFactoryWrapperScopedAliases(
    call: ts.CallExpression,
    requireAliases: Set<string>,
    moduleAliases: Set<string>,
): {
    fn: ts.FunctionDeclaration | ts.FunctionExpression | ts.ArrowFunction;
    factoryArgument: ts.Expression;
    requireAliases: Set<string>;
    moduleAliases: Set<string>;
} | null {
    const wrapper = commonJsFactoryWrapperInvocation(call);
    if (!wrapper || wrapper.args.length < wrapper.fn.parameters.length) return null;
    let nextRequireAliases: Set<string> | null = null;
    let nextModuleAliases: Set<string> | null = null;
    for (let index = 0; index < wrapper.fn.parameters.length; index++) {
        const param = wrapper.fn.parameters[index]!;
        if (!ts.isIdentifier(param.name)) continue;
        const arg = wrapper.args[index]!;
        if (isCommonJsRequireCallee(arg, requireAliases, moduleAliases)) {
            nextRequireAliases ??= new Set(requireAliases);
            nextRequireAliases.add(param.name.text);
            continue;
        }
        if (commonJsModuleArgument(arg, moduleAliases)) {
            nextModuleAliases ??= new Set(moduleAliases);
            nextModuleAliases.add(param.name.text);
        }
    }
    if (!nextRequireAliases && !nextModuleAliases) return null;
    return {
        fn: wrapper.fn,
        factoryArgument: wrapper.factoryArgument,
        requireAliases: nextRequireAliases ?? requireAliases,
        moduleAliases: nextModuleAliases ?? moduleAliases,
    };
}

function commonJsDirectFactoryScopedAliases(
    call: ts.CallExpression,
    requireAliases: Set<string>,
    moduleAliases: Set<string>,
): {
    fn: ts.FunctionDeclaration | ts.FunctionExpression | ts.ArrowFunction;
    requireAliases: Set<string>;
    moduleAliases: Set<string>;
} | null {
    const invocation = commonJsDirectFactoryInvocation(call);
    if (!invocation || invocation.args.length < invocation.fn.parameters.length) return null;
    const fn = invocation.fn;
    let nextRequireAliases: Set<string> | null = null;
    let nextModuleAliases: Set<string> | null = null;
    for (let index = 0; index < fn.parameters.length; index++) {
        const param = fn.parameters[index]!;
        if (!ts.isIdentifier(param.name)) continue;
        const arg = invocation.args[index]!;
        if (isCommonJsRequireCallee(arg, requireAliases, moduleAliases)) {
            nextRequireAliases ??= new Set(requireAliases);
            nextRequireAliases.add(param.name.text);
        } else if (commonJsModuleArgument(arg, moduleAliases)) {
            nextModuleAliases ??= new Set(moduleAliases);
            nextModuleAliases.add(param.name.text);
        }
    }
    if (!nextRequireAliases && !nextModuleAliases) return null;
    return {
        fn,
        requireAliases: nextRequireAliases ?? requireAliases,
        moduleAliases: nextModuleAliases ?? moduleAliases,
    };
}

function commonJsDirectFactoryFunction(
    call: ts.CallExpression,
): ts.FunctionDeclaration | ts.FunctionExpression | ts.ArrowFunction | null {
    if (!ts.isIdentifier(call.expression)) return null;
    return commonJsDirectFactoryFunctionForName(call.getSourceFile(), call.expression.text);
}

function commonJsDirectFactoryFunctionForName(
    sourceFile: ts.SourceFile,
    name: string,
    seen: Set<string> = new Set(),
): ts.FunctionDeclaration | ts.FunctionExpression | ts.ArrowFunction | null {
    if (seen.has(name)) return null;
    seen.add(name);
    for (const stmt of sourceFile.statements) {
        if (ts.isFunctionDeclaration(stmt) && stmt.name?.text === name) return stmt;
        if (!ts.isVariableStatement(stmt)) continue;
        for (const decl of stmt.declarationList.declarations) {
            if (!ts.isIdentifier(decl.name) || decl.name.text !== name || !decl.initializer) continue;
            if (ts.isFunctionExpression(decl.initializer) || ts.isArrowFunction(decl.initializer)) {
                return decl.initializer;
            }
            let init = decl.initializer;
            while (ts.isParenthesizedExpression(init)) init = init.expression;
            if (ts.isIdentifier(init)) {
                return commonJsDirectFactoryFunctionForName(sourceFile, init.text, seen);
            }
        }
    }
    return null;
}

function commonJsDirectFactoryFunctionForExpression(
    sourceFile: ts.SourceFile,
    expr: ts.Expression,
): ts.FunctionDeclaration | ts.FunctionExpression | ts.ArrowFunction | null {
    let cur = expr;
    while (ts.isParenthesizedExpression(cur)) cur = cur.expression;
    if (ts.isFunctionExpression(cur) || ts.isArrowFunction(cur)) return cur;
    return ts.isIdentifier(cur) ? commonJsDirectFactoryFunctionForName(sourceFile, cur.text) : null;
}

function commonJsDirectFactoryInvocation(call: ts.CallExpression): {
    fn: ts.FunctionDeclaration | ts.FunctionExpression | ts.ArrowFunction;
    args: readonly ts.Expression[];
} | null {
    let callee: ts.Expression = call.expression;
    while (ts.isParenthesizedExpression(callee)) callee = callee.expression;
    if (ts.isIdentifier(callee)) {
        const fn = commonJsDirectFactoryFunction(call);
        return fn ? { fn, args: call.arguments } : null;
    }
    if (ts.isFunctionExpression(callee) || ts.isArrowFunction(callee)) {
        return { fn: callee, args: call.arguments };
    }
    if (ts.isPropertyAccessExpression(callee)) {
        let target: ts.Expression = callee.expression;
        while (ts.isParenthesizedExpression(target)) target = target.expression;
        if (!ts.isIdentifier(target) && !ts.isFunctionExpression(target) && !ts.isArrowFunction(target)) return null;
        const reflectApply = ts.isIdentifier(target) && target.text === "Reflect" && callee.name.text === "apply";
        const fn = reflectApply
            ? (() => {
                let factoryArg = call.arguments[0];
                while (factoryArg && ts.isParenthesizedExpression(factoryArg)) factoryArg = factoryArg.expression;
                return factoryArg ? commonJsDirectFactoryFunctionForExpression(call.getSourceFile(), factoryArg) : null;
            })()
            : commonJsDirectFactoryFunctionForExpression(call.getSourceFile(), target);
        if (!fn) return null;
        if (reflectApply) {
            let argArray = call.arguments[2];
            while (argArray && ts.isParenthesizedExpression(argArray)) argArray = argArray.expression;
            return argArray && ts.isArrayLiteralExpression(argArray)
                ? { fn, args: argArray.elements }
                : null;
        }
        if (callee.name.text === "call") return { fn, args: call.arguments.slice(1) };
        if (callee.name.text === "apply" && call.arguments.length >= 2) {
            let argArray = call.arguments[1]!;
            while (ts.isParenthesizedExpression(argArray)) argArray = argArray.expression;
            return ts.isArrayLiteralExpression(argArray) ? { fn, args: argArray.elements } : null;
        }
        return null;
    }
    if (ts.isCallExpression(callee)) {
        let bindCallee: ts.Expression = callee.expression;
        while (ts.isParenthesizedExpression(bindCallee)) bindCallee = bindCallee.expression;
        if (!ts.isPropertyAccessExpression(bindCallee)) return null;
        let bindTarget: ts.Expression = bindCallee.expression;
        while (ts.isParenthesizedExpression(bindTarget)) bindTarget = bindTarget.expression;
        if (bindCallee.name.text !== "bind") return null;
        const fn = commonJsDirectFactoryFunctionForExpression(call.getSourceFile(), bindTarget);
        return fn ? { fn, args: call.arguments } : null;
    }
    return null;
}

function commonJsFactoryWrapperInvocation(call: ts.CallExpression): {
    fn: ts.FunctionDeclaration | ts.FunctionExpression | ts.ArrowFunction;
    factoryArgument: ts.Expression;
    args: readonly ts.Expression[];
} | null {
    const outer = commonJsIifeCallee(call.expression);
    if (!outer || !ts.isBlock(outer.body) || call.arguments.length < outer.parameters.length) return null;
    const factories = new Map<string, {
        fn: ts.FunctionDeclaration | ts.FunctionExpression | ts.ArrowFunction;
        argument: ts.Expression;
    }>();
    for (let index = 0; index < outer.parameters.length; index++) {
        const param = outer.parameters[index]!;
        if (!ts.isIdentifier(param.name)) continue;
        let arg = call.arguments[index]!;
        while (ts.isParenthesizedExpression(arg)) arg = arg.expression;
        const fn = commonJsDirectFactoryFunctionForExpression(call.getSourceFile(), arg);
        if (fn) factories.set(param.name.text, { fn, argument: call.arguments[index]! });
    }
    if (factories.size === 0) return null;
    const invocations: {
        fn: ts.FunctionDeclaration | ts.FunctionExpression | ts.ArrowFunction;
        factoryArgument: ts.Expression;
        args: readonly ts.Expression[];
    }[] = [];
    const visit = (node: ts.Node): void => {
        if (
            node !== outer &&
            (
                ts.isFunctionExpression(node) ||
                ts.isFunctionDeclaration(node) ||
                ts.isArrowFunction(node) ||
                ts.isMethodDeclaration(node) ||
                ts.isGetAccessorDeclaration(node) ||
                ts.isSetAccessorDeclaration(node)
            )
        ) {
            return;
        }
        if (ts.isCallExpression(node)) {
            let callee: ts.Expression = node.expression;
            while (ts.isParenthesizedExpression(callee)) callee = callee.expression;
            if (ts.isIdentifier(callee)) {
                const factory = factories.get(callee.text);
                if (factory) {
                    invocations.push({ fn: factory.fn, factoryArgument: factory.argument, args: node.arguments });
                }
            } else if (ts.isPropertyAccessExpression(callee)) {
                let target: ts.Expression = callee.expression;
                while (ts.isParenthesizedExpression(target)) target = target.expression;
                if (ts.isIdentifier(target)) {
                    if (target.text === "Reflect" && callee.name.text === "apply" && node.arguments.length >= 3) {
                        let factoryArg = node.arguments[0]!;
                        while (ts.isParenthesizedExpression(factoryArg)) factoryArg = factoryArg.expression;
                        if (ts.isIdentifier(factoryArg)) {
                            const factory = factories.get(factoryArg.text);
                            if (factory) {
                                let argArray = node.arguments[2]!;
                                while (ts.isParenthesizedExpression(argArray)) argArray = argArray.expression;
                                if (ts.isArrayLiteralExpression(argArray)) {
                                    invocations.push({ fn: factory.fn, factoryArgument: factory.argument, args: argArray.elements });
                                }
                            }
                        }
                    } else {
                        const factory = factories.get(target.text);
                        if (factory && callee.name.text === "call") {
                            invocations.push({ fn: factory.fn, factoryArgument: factory.argument, args: node.arguments.slice(1) });
                        } else if (factory && callee.name.text === "apply" && node.arguments.length >= 2) {
                            let argArray = node.arguments[1]!;
                            while (ts.isParenthesizedExpression(argArray)) argArray = argArray.expression;
                            if (ts.isArrayLiteralExpression(argArray)) {
                                invocations.push({ fn: factory.fn, factoryArgument: factory.argument, args: argArray.elements });
                            }
                        }
                    }
                }
            } else if (ts.isCallExpression(callee)) {
                let bindCallee: ts.Expression = callee.expression;
                while (ts.isParenthesizedExpression(bindCallee)) bindCallee = bindCallee.expression;
                if (ts.isPropertyAccessExpression(bindCallee)) {
                    let bindTarget: ts.Expression = bindCallee.expression;
                    while (ts.isParenthesizedExpression(bindTarget)) bindTarget = bindTarget.expression;
                    if (ts.isIdentifier(bindTarget) && bindCallee.name.text === "bind") {
                        const factory = factories.get(bindTarget.text);
                        if (factory) {
                            invocations.push({ fn: factory.fn, factoryArgument: factory.argument, args: node.arguments });
                        }
                    }
                }
            }
        }
        ts.forEachChild(node, visit);
    };
    visit(outer.body);
    return invocations.length === 1 ? invocations[0]! : null;
}

function requireCallSpecifier(expr: ts.Expression, requireAliases: Set<string>, moduleAliases: Set<string>): string | null {
    return staticRequireCallSpecifier(expr, requireAliases, moduleAliases);
}

function requireCallSpecifiers(expr: ts.Expression, requireAliases: Set<string>, moduleAliases: Set<string>): string[] | null {
    return staticRequireCallSpecifiers(expr, requireAliases, moduleAliases);
}

function commonJsIifeScopedAliases(
    call: ts.CallExpression,
    requireAliases: Set<string>,
    moduleAliases: Set<string>,
): { fn: ts.FunctionExpression | ts.ArrowFunction; requireAliases: Set<string>; moduleAliases: Set<string> } | null {
    const fn = commonJsIifeCallee(call.expression);
    if (!fn || call.arguments.length < fn.parameters.length) return null;
    let nextRequireAliases: Set<string> | null = null;
    let nextModuleAliases: Set<string> | null = null;
    for (let index = 0; index < fn.parameters.length; index++) {
        const param = fn.parameters[index]!;
        if (!ts.isIdentifier(param.name)) continue;
        const arg = call.arguments[index]!;
        if (isCommonJsRequireCallee(arg, requireAliases, moduleAliases)) {
            nextRequireAliases ??= new Set(requireAliases);
            nextRequireAliases.add(param.name.text);
            continue;
        }
        if (commonJsModuleArgument(arg, moduleAliases)) {
            nextModuleAliases ??= new Set(moduleAliases);
            nextModuleAliases.add(param.name.text);
        }
    }
    if (!nextRequireAliases && !nextModuleAliases) return null;
    return {
        fn,
        requireAliases: nextRequireAliases ?? requireAliases,
        moduleAliases: nextModuleAliases ?? moduleAliases,
    };
}

function commonJsIifeCallee(expr: ts.Expression): ts.FunctionExpression | ts.ArrowFunction | null {
    let cur = expr;
    while (ts.isParenthesizedExpression(cur)) cur = cur.expression;
    return ts.isFunctionExpression(cur) || ts.isArrowFunction(cur) ? cur : null;
}

function commonJsModuleArgument(expr: ts.Expression, moduleAliases: Set<string>): boolean {
    let cur = expr;
    while (ts.isParenthesizedExpression(cur)) cur = cur.expression;
    return ts.isIdentifier(cur) && (cur.text === "module" || moduleAliases.has(cur.text));
}

function commonJsModuleAliases(sf: ts.SourceFile): Set<string> {
    const aliases = new Set<string>();
    const visit = (node: ts.Node): void => {
        if (ts.isVariableDeclaration(node) && ts.isIdentifier(node.name) && node.initializer) {
            let init = node.initializer;
            while (ts.isParenthesizedExpression(init)) init = init.expression;
            if (ts.isIdentifier(init) && init.text === "module") aliases.add(node.name.text);
        }
        if (ts.isParameter(node) && ts.isIdentifier(node.name)) {
            const arg = commonJsIifeParameterArgument(node);
            if (arg && commonJsModuleArgument(arg, aliases)) aliases.add(node.name.text);
        }
        ts.forEachChild(node, visit);
    };
    visit(sf);
    return aliases;
}

function commonJsRequireAliases(sf: ts.SourceFile, moduleAliases: Set<string>): Set<string> {
    const aliases = new Set<string>();
    const visit = (node: ts.Node): void => {
        if (ts.isVariableDeclaration(node) && node.initializer) {
            let init: ts.Expression = node.initializer;
            while (ts.isParenthesizedExpression(init)) init = init.expression;
            if (ts.isIdentifier(node.name) && isCommonJsRequireAliasInitializer(init, moduleAliases, aliases)) {
                aliases.add(node.name.text);
            }
            if (ts.isObjectBindingPattern(node.name) && isCommonJsModuleAliasInitializer(init, moduleAliases)) {
                for (const element of node.name.elements) {
                    if (!ts.isIdentifier(element.name) || element.initializer || element.dotDotDotToken) continue;
                    if (staticPropertyName(element.propertyName ?? element.name) === "require") {
                        aliases.add(element.name.text);
                    }
                }
            }
        }
        if (ts.isParameter(node) && ts.isIdentifier(node.name)) {
            const arg = commonJsIifeParameterArgument(node);
            if (arg && isCommonJsRequireCallee(arg, aliases, moduleAliases)) aliases.add(node.name.text);
        }
        ts.forEachChild(node, visit);
    };
    visit(sf);
    return aliases;
}

function isCommonJsRequireAliasInitializer(
    expr: ts.Expression,
    moduleAliases: Set<string>,
    requireAliases: Set<string>,
): boolean {
    return isCommonJsRequireCallee(expr, requireAliases, moduleAliases);
}

function isCommonJsModuleAliasInitializer(expr: ts.Expression, moduleAliases: Set<string>): boolean {
    return ts.isIdentifier(expr) && (expr.text === "module" || moduleAliases.has(expr.text));
}

function staticPropertyName(name: ts.PropertyName | ts.BindingName): string | null {
    return literalPropertyKey(name);
}

function commonJsIifeParameterArgument(param: ts.ParameterDeclaration): ts.Expression | null {
    if (!ts.isIdentifier(param.name)) return null;
    const fn = param.parent;
    if (!ts.isFunctionExpression(fn) && !ts.isArrowFunction(fn)) return null;
    const index = fn.parameters.indexOf(param);
    if (index < 0) return null;
    const call = commonJsIifeCallForFunction(fn);
    if (call && index < call.arguments.length) return call.arguments[index]!;
    const wrapper = commonJsFactoryWrapperInvocationForFunction(fn);
    return wrapper && index < wrapper.args.length ? wrapper.args[index]! : null;
}

function commonJsIifeCallForFunction(fn: ts.FunctionExpression | ts.ArrowFunction): ts.CallExpression | null {
    let expr: ts.Expression = fn;
    let parent: ts.Node | undefined = fn.parent;
    while (parent && ts.isParenthesizedExpression(parent)) {
        expr = parent;
        parent = parent.parent;
    }
    return parent && ts.isCallExpression(parent) && parent.expression === expr ? parent : null;
}

function commonJsFactoryWrapperInvocationForFunction(fn: ts.FunctionExpression | ts.ArrowFunction): {
    args: readonly ts.Expression[];
} | null {
    let cur: ts.Node = fn;
    while (cur.parent) {
        const parent = cur.parent;
        if (ts.isCallExpression(parent)) {
            const wrapper = commonJsFactoryWrapperInvocation(parent);
            if (wrapper?.fn === fn) return { args: wrapper.args };
        }
        if (ts.isSourceFile(parent)) return null;
        cur = parent;
    }
    return null;
}

/** Loading traverses the complete static request graph before evaluation.
 * A failed record prevents every parent body and preserves its source origin. */
export function moduleLoadFailures(graph:ModuleGraph):ReadonlyMap<string,ModuleSourceFailure>{
    const result=new Map<string,ModuleSourceFailure>(),parents=new Map<string,Set<string>>(),pending:string[]=[];
    for(const [id,info]of graph.modules){
        if(info.sourceFailure||info.linkFailure){result.set(id,(info.sourceFailure??info.linkFailure)!);pending.push(id);}
        for(const dependency of info.resolvedModuleRequests.values()){
            let owners=parents.get(dependency);if(!owners){owners=new Set();parents.set(dependency,owners);}owners.add(id);
        }
    }
    while(pending.length){const id=pending.pop()!,failure=result.get(id)!;
        for(const parent of parents.get(id)??[])if(!result.has(parent)){result.set(parent,failure);pending.push(parent);}
    }
    return result;
}
