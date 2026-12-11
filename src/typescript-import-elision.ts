import ts from "typescript";

/* TypeScript import elision. With verbatimModuleSyntax off (TypeScript 7's
 * default, which this compiler keeps), TypeScript's own emit drops every
 * import binding a TypeScript file never references as a value, and every
 * `export {...}` specifier that does not name a value:
 *
 * - an import specifier, default binding or namespace binding survives only
 *   when the checker marked its alias referenced
 *   (EmitResolver.isReferencedAliasDeclaration);
 * - an export specifier survives only when it names a value
 *   (EmitResolver.isValueAliasDeclaration);
 * - an import declaration whose clause keeps no binding, and an
 *   `export {...}` declaration that keeps no specifier, is dropped entirely,
 *   so its module is not requested and does not evaluate for that file.
 *
 * `import "m"`, `export * from "m"`, `export * as ns from "m"` and every
 * JavaScript file are kept as written. The answers come from the checker's
 * emit resolver itself (the rule TypeScript's ts transformer applies), so
 * there is no second reference walk to drift from it. A file the checker
 * skips (`// @ts-nocheck`, or noCheck) has its references marked first, by
 * the resolver's markLinkedReferences over every node outside import
 * declarations, as TypeScript's emitter does for such a file. A file whose check
 * cannot run (the resilient checker answered a stack overflow) keeps every
 * declaration as written. */

interface AliasResolver {
    isReferencedAliasDeclaration(node: ts.Node, checkChildren?: boolean): boolean;
    isValueAliasDeclaration(node: ts.Node): boolean;
    markLinkedReferences(node: ts.Node): void;
}

const elided = new WeakSet<ts.Node>();

/** Whether TypeScript's emit drops this import declaration, import clause
 * (its default binding), namespace import, import specifier, export
 * declaration or export specifier. */
export function typeScriptElided(node: ts.Node): boolean {
    return elided.has(node);
}

function hasModuleEdges(source: ts.SourceFile): boolean {
    return source.statements.some(statement => ts.isImportDeclaration(statement) || ts.isExportDeclaration(statement));
}

/** TypeScript emit's markLinkedReferences(file): every node but import
 * declarations and unexported import-equals declarations, iteratively. */
function markLinkedReferences(source: ts.SourceFile, resolver: AliasResolver): void {
    const pending: ts.Node[] = [];
    const push = (node: ts.Node): void => { pending.push(node); };
    ts.forEachChild(source, push);
    while (pending.length > 0) {
        const node = pending.pop()!;
        if (ts.isImportDeclaration(node)) continue;
        if (ts.isImportEqualsDeclaration(node) && !ts.getModifiers(node)?.some(modifier => modifier.kind === ts.SyntaxKind.ExportKeyword)) continue;
        resolver.markLinkedReferences(node);
        ts.forEachChild(node, push);
    }
}

/** Record the elided import and export bindings of every TypeScript file of
 * the program. Idempotent: a node's answer depends only on its own file. */
export function recordTypeScriptImportElision(program: ts.Program): void {
    // The checker is made only for a TypeScript file with module edges: a
    // program of JavaScript sources is never bound or checked here.
    let checker: (ts.TypeChecker & { getEmitResolver?(source: ts.SourceFile): AliasResolver | undefined }) | undefined;
    for (const source of program.getSourceFiles()) {
        if (source.isDeclarationFile || source.flags & ts.NodeFlags.JavaScriptFile || /\.json$/i.test(source.fileName) ||
            !hasModuleEdges(source)) continue;
        checker ??= program.getTypeChecker();
        if (typeof checker.getEmitResolver !== "function")
            throw new Error("TypeScript import elision requires the checker's emit resolver");
        const resolver = checker.getEmitResolver(source);
        if (!resolver) continue;
        if (program.getCompilerOptions().noCheck || (source as ts.SourceFile & { checkJsDirective?: { enabled: boolean } }).checkJsDirective?.enabled === false) markLinkedReferences(source, resolver);
        for (const statement of source.statements) {
            if (ts.isImportDeclaration(statement)) {
                const clause = statement.importClause;
                if (!clause || clause.isTypeOnly) continue;
                let kept = false;
                if (clause.name) {
                    if (resolver.isReferencedAliasDeclaration(clause)) kept = true; else elided.add(clause);
                }
                const bindings = clause.namedBindings;
                if (bindings && ts.isNamespaceImport(bindings)) {
                    if (resolver.isReferencedAliasDeclaration(bindings)) kept = true; else elided.add(bindings);
                } else if (bindings) {
                    for (const element of bindings.elements) {
                        if (!element.isTypeOnly && resolver.isReferencedAliasDeclaration(element)) kept = true; else elided.add(element);
                    }
                }
                if (!kept) elided.add(statement);
            } else if (ts.isExportDeclaration(statement)) {
                const clause = statement.exportClause;
                if (statement.isTypeOnly || !clause || !ts.isNamedExports(clause)) continue;
                let kept = false;
                for (const element of clause.elements) {
                    if (!element.isTypeOnly && resolver.isValueAliasDeclaration(element)) kept = true; else elided.add(element);
                }
                if (!kept) elided.add(statement);
            }
        }
    }
}
