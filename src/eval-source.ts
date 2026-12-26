import ts from "typescript";
import { earlyControlFlowStaticSemanticsFailure } from "./control-static-semantics";
import { earlyFunctionStaticSemanticsFailure } from "./function-static-semantics";
import { earlyRegExpLiteralFailure, primeRegExpLiterals } from "./regexp-static-semantics";
import { directEvalContext } from "./eval-context";
import { earlyShortCircuitMixFailure } from "./function-static-semantics";
import { earlyPrivateStaticSemanticsFailure } from "./emit/private-names";
import { createEcmaSourceFile, ecmaDirectivePrologueHasUseStrict, ecmaParseGoal } from "./ecmascript-source";
import { sourceEvaluationInvocations } from "./source-value-flow";
import type { SourceValueGraphEntries } from "./source-value-flow";
import { evalSourceChoiceLimit } from "./source-value-flow";
import { SOURCE_FAMILY_MEMBER_BOUND, codeUnitRanges, identifiersInOrder, regularExpressionLiteralsInOrder, sourceFamilyHoles, sourceFamilyKey, sourceFamilyMember, sourceFamilyMemberCount,
    type EvalSourceFamilyClass, type SourceFamily } from "./eval-source-family";

export interface EvalSourceEntry { readonly source: string; readonly entry: string | null; readonly domain?: string; readonly family?: EvalSourceFamilyClass; }
export interface DirectEvalSourceEntry extends EvalSourceEntry { readonly strictCaller: boolean; readonly strict: boolean; readonly context?: number; }
export interface IndirectEvalSourceEntry extends EvalSourceEntry { readonly strict: boolean; }
export interface SourceEvalPlan {
    readonly unresolvedCalls?: readonly ts.Node[];
    readonly agentEntries?: readonly EvalSourceEntry[];
    readonly evalScriptEntries?: readonly EvalSourceEntry[];
    readonly directEvalEntries?: readonly DirectEvalSourceEntry[];
    readonly indirectEvalEntries?: readonly IndirectEvalSourceEntry[];
}
export interface EvalSourceRequest {
    readonly domain?: string;
    readonly kind: "script" | "direct" | "indirect" | "agent";
    readonly source: string;
    readonly strictCaller: boolean;
    readonly strict: boolean;
    /** PerformEval context bits of a direct eval (src/eval-context.ts); 0 otherwise. */
    readonly context: number;
    /** For one class of a source family (src/eval-source-family.ts): the
     * family and the members the class covers; `source` is its representative. */
    readonly family?: EvalSourceFamilyClass;
}
export function evalSourceKey(request: EvalSourceRequest): string { return JSON.stringify(request.kind==="agent"?{...request,domain:undefined}:request); }
export function evalSourceRequest(kind: EvalSourceRequest["kind"], source: string, strictCaller = false,domain?:string, context = 0): EvalSourceRequest {
    const parsed = createEcmaSourceFile("eval-source.js", source, ts.ScriptTarget.ESNext, true, ts.ScriptKind.JS, "script");
    return {kind, source, strictCaller, strict: strictCaller || ecmaDirectivePrologueHasUseStrict(parsed.statements), context: kind === "direct" ? context : 0,...(domain?{domain}:{})};
}

export function sourceFileIsStrict(source: ts.SourceFile): boolean {
    return ecmaParseGoal(source) === "module" || ecmaDirectivePrologueHasUseStrict(source.statements);
}
export function directEvalIsStrict(node: ts.Node, inherited: boolean): boolean {
    for (let current: ts.Node | undefined = node; current; current = current.parent) {
        if (ts.isClassLike(current) || ts.isClassStaticBlockDeclaration(current)) return true;
        if (ts.isFunctionLike(current) && "body" in current && current.body && ts.isBlock(current.body) &&
            ecmaDirectivePrologueHasUseStrict(current.body.statements)) return true;
    }
    return inherited;
}

/** Both physical and virtual source programs project this same value graph. */
export function evaluationSourceRequests(program: ts.Program, entries: SourceValueGraphEntries = {},
    strictContexts: ReadonlyMap<string, boolean> = new Map()): {
        hasEvaluations: boolean;
        requests: readonly EvalSourceRequest[];
        /** The files whose calls request each source, by evalSourceKey. */
        referrers: ReadonlyMap<string, ReadonlySet<string>>;
        unresolved: readonly { node: ts.Node; direct: boolean; operation: "eval" | "eval-script" | "agent-start" }[];
    } {
    const requests = new Map<string, EvalSourceRequest>(), unresolved = [], referrers = new Map<string, Set<string>>();
    const invocations = sourceEvaluationInvocations(program, entries);
    for (const invocation of invocations) {
        const file = invocation.node.getSourceFile();
        const strictCaller = invocation.direct && ts.isCallExpression(invocation.node) && directEvalIsStrict(invocation.node, strictContexts.get(file.fileName) ?? sourceFileIsStrict(file));
        const kind = invocation.operation === "agent-start" ? "agent" : invocation.operation === "eval-script" ? "script" : invocation.direct ? "direct" : "indirect";
        const context = invocation.direct ? directEvalContext(invocation.node) : 0;
        // A source family is the classes of its members (sourceFamilyRequests);
        // one that does not partition keeps the call an unresolved source.
        const familyRequests: EvalSourceRequest[] = [];
        let familiesResolved = true;
        for (const family of invocation.families ?? []) {
            const classes = sourceFamilyRequests(family, kind, strictCaller, invocation.domain, context);
            if (classes) familyRequests.push(...classes); else familiesResolved = false;
        }
        if (invocation.choices === null || !familiesResolved) unresolved.push({ node: invocation.node, direct: invocation.direct, operation: invocation.operation });
        for (const request of [...(invocation.choices ?? invocation.pendingChoices ?? []).map(source => evalSourceRequest(kind, source, strictCaller, invocation.domain, context)), ...familyRequests]) {
            const key = evalSourceKey(request);
            requests.set(key, request);
            let files = referrers.get(key);
            if (!files) { files = new Set(); referrers.set(key, files); }
            files.add(file.fileName);
        }
    }
    return { hasEvaluations: invocations.length > 0, requests: [...requests.values()], referrers, unresolved };
}

/** The Script PerformEval parses for a request: a strict caller's eval code
 * with a "use strict" prologue (a HashbangComment is only a comment at the
 * start of the Script, so it stays first), and where the source starts in it. */
function evalSourceFile(request: EvalSourceRequest): { readonly file: ts.SourceFile; readonly inserted: number; readonly at: number } {
    const hashbang = /^#![^\r\n\u2028\u2029]*(?:\r\n|[\n\r\u2028\u2029]|$)/.exec(request.source)?.[0] ?? "";
    const prologue = request.strict ? '"use strict";\n' : "";
    const text = hashbang + prologue + request.source.slice(hashbang.length);
    return { file: createEcmaSourceFile("eval-source.js", text, ts.ScriptTarget.ESNext, true, ts.ScriptKind.JS, "script"), inserted: prologue.length, at: hashbang.length };
}
function evalSourceFileIsValid(request: EvalSourceRequest, file: ts.SourceFile): boolean {
    return !(file as ts.SourceFile & { parseDiagnostics?: readonly ts.Diagnostic[] }).parseDiagnostics?.length &&
        !earlyControlFlowStaticSemanticsFailure(file) &&
        !earlyFunctionStaticSemanticsFailure(file, request.kind === "direct" || request.kind === "indirect" ? request.context : null,
            request.kind === "script" || request.kind === "agent") &&
        !earlyPrivateStaticSemanticsFailure(file, request.kind === "direct") && !earlyRegExpLiteralFailure(file) &&
        !earlyShortCircuitMixFailure(file);
}
export function evalSourceIsValid(request: EvalSourceRequest): boolean {
    return evalSourceFileIsValid(request, evalSourceFile(request).file);
}

/** How a valid member parses, as a key equal for members whose evaluations
 * differ at most in the pattern of a RegularExpressionLiteral holding a hole:
 * every node's kind and span and every leaf's text, with the hole code units
 * of such a pattern written as placeholders (and the literal's preorder
 * ordinal and pattern recorded in `regexps`). A hole anywhere else in a leaf
 * (an identifier, a string, a template, a literal's flags) keeps its code
 * unit in the key, and so does a hole in a function's or class's source
 * text, which Function.prototype.toString returns. Comments and other trivia
 * are not nodes: a hole there leaves the key as it is. */
function familyMemberShape(file: ts.SourceFile, holes: readonly number[], units: readonly number[],
    regexps: { ordinal: number; pattern: number[] }[], identifiers: { ordinal: number; pattern: number[] }[]): string {
    // A function's code runs after its evaluation returns, when the current
    // parse unit is its caller's: a hole inside one is never read at run
    // time, so the code unit stays in the key (one class per code unit).
    const parts: string[] = [], pending: { node: ts.Node; fixed: boolean }[] = [{ node: file, fixed: false }];
    const names = new Map<string, number>();
    for (const identifier of identifiersInOrder(file)) names.set(identifier.text, (names.get(identifier.text) ?? 0) + 1);
    let ordinal = 0, identifierOrdinal = 0;
    while (pending.length) {
        const { node, fixed: enclosed } = pending.pop()!, start = node.getStart(file), end = node.end;
        parts.push(`${node.kind}:${start}:${end}`);
        const covered = holes.flatMap((offset, index) => offset >= start && offset < end ? [index] : []);
        const fixed = enclosed || (covered.length > 0 && (ts.isFunctionLike(node) || ts.isClassLike(node)));
        if (fixed && !enclosed) parts.push("@" + covered.map(index => units[index]).join(","));
        const children: ts.Node[] = [];
        ts.forEachChild(node, child => { children.push(child); });
        if (!children.length) {
            const text = node.getText(file);
            if (ts.isRegularExpressionLiteral(node)) {
                const close = start + text.lastIndexOf("/");
                if (!fixed && covered.length && covered.every(index => holes[index]! > start && holes[index]! < close)) {
                    const pattern: number[] = [];
                    for (let at = start + 1; at < close; at++) {
                        const hole = holes.indexOf(at);
                        pattern.push(hole >= 0 ? -(hole + 1) : file.text.charCodeAt(at));
                    }
                    regexps.push({ ordinal, pattern });
                    parts.push(`/${pattern.map(unit => unit < 0 ? `#${-unit}` : String(unit)).join(",")}/${text.slice(close - start + 1)}`);
                } else parts.push(JSON.stringify(text));
                ordinal++;
            } else if (ts.isIdentifier(node)) {
                // The name a var declaration (no initializer, outside a
                // function) declares, and that no other identifier of the
                // code spells: only EvalDeclarationInstantiation reads it, by
                // its String value, so its holes are read at run time.
                const declaration = node.parent;
                if (!fixed && covered.length && !text.includes("\\") && names.get(node.text) === 1 &&
                    ts.isVariableDeclaration(declaration) && declaration.name === node && !declaration.initializer &&
                    ts.isVariableDeclarationList(declaration.parent) && !(declaration.parent.flags & ts.NodeFlags.BlockScoped) &&
                    ts.isVariableStatement(declaration.parent.parent)) {
                    const pattern: number[] = [];
                    for (let at = start; at < end; at++) {
                        const hole = holes.indexOf(at);
                        pattern.push(hole >= 0 ? -(hole + 1) : file.text.charCodeAt(at));
                    }
                    identifiers.push({ ordinal: identifierOrdinal, pattern });
                    parts.push(`$${pattern.map(unit => unit < 0 ? `#${-unit}` : String(unit)).join(",")}`);
                } else parts.push(JSON.stringify(text));
                identifierOrdinal++;
            } else parts.push(JSON.stringify(text));
        }
        for (let index = children.length - 1; index >= 0; index--) pending.push({ node: children[index]!, fixed });
    }
    return parts.join(" ");
}

/** The requests of one source family: its members partitioned by how they
 * parse (familyMemberShape, or all invalid members together: PerformEval
 * throws a SyntaxError for each), one request per class whose source is the
 * class's first member. Null when the family has more members than one
 * code-unit hole or more classes than an eval site may list
 * (evalSourceChoiceLimit), which keeps the call an unresolved source. */
const familyPartitions = new Map<string, EvalSourceRequest[] | null>();
export function sourceFamilyRequests(family: SourceFamily, kind: EvalSourceRequest["kind"], strictCaller: boolean, domain: string | undefined, context: number): EvalSourceRequest[] | null {
    // Discovery asks again each round; a family's partition depends only on
    // these inputs.
    const memo = JSON.stringify([sourceFamilyKey(family), kind, strictCaller, domain ?? null, context, evalSourceChoiceLimit()]);
    if (familyPartitions.has(memo)) return familyPartitions.get(memo)!;
    const partition = partitionSourceFamily(family, kind, strictCaller, domain, context);
    familyPartitions.set(memo, partition);
    return partition;
}
function partitionSourceFamily(family: SourceFamily, kind: EvalSourceRequest["kind"], strictCaller: boolean, domain: string | undefined, context: number): EvalSourceRequest[] | null {
    const count = sourceFamilyMemberCount(family);
    if (count > SOURCE_FAMILY_MEMBER_BOUND) return null;
    const holes = sourceFamilyHoles(family).map(hole => hole.offset), key = sourceFamilyKey(family);
    const members = Array.from({ length: count }, (_, index) => {
        const member = sourceFamilyMember(family, index), request = evalSourceRequest(kind, member.text, strictCaller, domain, context);
        return { member, request, parsed: evalSourceFile(request) };
    });
    primeRegExpLiterals(members.map(entry => entry.parsed.file));
    const classes = new Map<string, { first: number; indices: number[]; regexps: { ordinal: number; pattern: number[] }[]; identifiers: { ordinal: number; pattern: number[] }[] }>();
    for (const [index, { member, request, parsed }] of members.entries()) {
        const regexps: { ordinal: number; pattern: number[] }[] = [], identifiers: { ordinal: number; pattern: number[] }[] = [];
        // Offsets in the parsed Script: past a HashbangComment, the inserted
        // prologue moves the source.
        const offsets = holes.map(offset => offset < parsed.at ? offset : offset + parsed.inserted);
        const shape = evalSourceFileIsValid(request, parsed.file) ? familyMemberShape(parsed.file, offsets, member.units, regexps, identifiers) : "invalid";
        const existing = classes.get(shape);
        if (existing) existing.indices.push(index);
        else classes.set(shape, { first: index, indices: [index], regexps, identifiers });
        if (classes.size > evalSourceChoiceLimit()) return null;
    }
    return [...classes.values()].map(({ first, indices, regexps, identifiers }) => ({
        ...members[first]!.request,
        family: { key, family, members: codeUnitRanges(indices), regexps, identifiers },
    }));
}
