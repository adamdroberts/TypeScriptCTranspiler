import ts from "typescript";
import { unsupported } from "../diagnostics";
import { nativeTypeName } from "./native-type-identity";

export type CTypeKind =
    | "number"
    | "bigint"
    | "symbol"
    | "string"
    | "boolean"
    | "void"
    | "never"
    | "array"
    | "entry"
    | "class"
    | "map"
    | "set"


    | "promise"
    | "eventemitter"
    | "event"
    | "eventtarget"
    | "url"
    | "urlsearchparams"
    | "date"
    | "buffer"
    | "fsstats"

    | "dispatchqueue"
    | "function"
    | "environment"
    | "value"
    | "unsupported";

export interface CType {
    kind: CTypeKind;
    /** Spelling used in C declarations (e.g. "double", "tsc_str_t*", "Point_t*"). */
    c: string;
    /** For arrays/sets/object entries: element/value type. For maps: value type. */
    elem?: CType;
    /** For maps and object entries: key type. */
    key?: CType;
    /** For classes only: the C struct base name (e.g. "Point" -> Point_t). */
    className?: string;
    /** For first-class function/closure values. */
    params?: CType[];
    /** Native parameter projection of one actual argument List. */
    restIndex?: number;
    thisParam?: CType;
    ret?: CType;
    closureName?: string;
    /** Typed Promise.withResolvers record metadata while retaining boxed storage. */
    resolverElem?: CType;
}

export type TypeBindings = Map<string, CType>;

const typeBindingStack: TypeBindings[] = [];

type SourceTypeProjection = (node: ts.Node, type: ts.Type) => CType | null;
const sourceTypeProjections: SourceTypeProjection[] = [];
let projectingSourceType = false;

/** Keep physical source facts scoped to one emitter, including recursive
 * collection/callable mapping and nested generic binding contexts. */
export function withSourceTypeProjection<T>(projection: SourceTypeProjection, fn: () => T): T {
    sourceTypeProjections.push(projection);
    try { return fn(); } finally { sourceTypeProjections.pop(); }
}

export function withTypeBindings<T>(
    bindings: TypeBindings,
    fn: () => T,
): T {
    typeBindingStack.push(bindings);
    try {
        return fn();
    } finally {
        typeBindingStack.pop();
    }
}

export const T_NUMBER: CType = { kind: "number", c: "double" };
export const T_BIGINT: CType = { kind: "bigint", c: "tsc_bigint_t*" };
export const T_SYMBOL: CType = { kind: "symbol", c: "tsc_symbol_t*" };
export const T_STRING: CType = { kind: "string", c: "tsc_str_t*" };
export const T_BOOLEAN: CType = { kind: "boolean", c: "bool" };
export const T_VOID: CType = { kind: "void", c: "void" };
export const T_NEVER: CType = { kind: "never", c: "void" };

/* Void is a callable return convention, never a physical collection cell. */
function collectionCellType(type: CType): CType {
    return type.kind === "void" || type.kind === "never" ? T_VALUE : type;
}

/* BigInts compare by value, and callable adapters can share one language
 * identity despite distinct native pointers. Their keys use the boxed ABI. */
function collectionKeyType(type: CType): CType {
    return type.kind === "bigint" || type.kind === "function" ? T_VALUE : collectionCellType(type);
}

export function arrayType(elem: CType): CType {
    return { kind: "array", c: "tsc_array_t*", elem: collectionCellType(elem) };
}

export function entryType(elem: CType, key: CType = T_STRING): CType {
    return { kind: "entry", c: "tsc_object_entry_t", key: collectionCellType(key), elem: collectionCellType(elem) };
}

export function mapType_(key: CType, value: CType): CType {
    return { kind: "map", c: "tsc_map_t*", key: collectionKeyType(key), elem: collectionCellType(value) };
}

export function setType(elem: CType): CType {
    return { kind: "set", c: "tsc_set_t*", elem: collectionKeyType(elem) };
}

export function promiseType(elem: CType): CType {
    return { kind: "promise", c: "tsc_promise_t*", elem };
}

export function promiseResolverType(elem: CType): CType {
    return { kind: "value", c: "tsc_value_t", resolverElem: elem };
}

export const T_EVENT_EMITTER: CType = { kind: "eventemitter", c: "tsc_event_emitter_t*" };
export const T_EVENT: CType = { kind: "event", c: "tsc_event_t*" };
export const T_EVENT_TARGET: CType = { kind: "eventtarget", c: "tsc_event_target_t*" };
export const T_URL: CType = { kind: "url", c: "tsc_url_t*" };
export const T_URL_SEARCH_PARAMS: CType = { kind: "urlsearchparams", c: "tsc_url_search_params_t*" };
export const T_DATE: CType = { kind: "date", c: "tsc_date_t*" };
export const T_BUFFER: CType = { kind: "buffer", c: "tsc_buffer_t*" };
export const T_FS_STATS: CType = { kind: "fsstats", c: "tsc_fs_stats_t*" };
export const T_DISPATCH_QUEUE: CType = { kind: "dispatchqueue", c: "tsc_dispatch_queue_t*" };
export const T_VALUE: CType = { kind: "value", c: "tsc_value_t" };
/** Internal retained Function Environment Record; never inferred for user values. */
export const T_ENVIRONMENT: CType = { kind: "environment", c: "tsc_environment_t*" };

export function classType(className: string): CType {
    return { kind: "class", c: `${className}_t*`, className };
}

export function functionType(params: readonly CType[], ret: CType, thisParam?: CType, restIndex = -1): CType {
    const thisPart = thisParam ? `this_${typeNamePart(thisParam)}_` : "";
    const closureName = `tsc_fn_${thisPart}${params.length ? params.map(typeNamePart).join("_") : "void"}_to_${typeNamePart(ret)}_t`;
    return {
        kind: "function",
        c: `${closureName}*`,
        params: [...params],
        restIndex,
        thisParam,
        ret,
        closureName,
    };
}

function isThisParameter(p: ts.ParameterDeclaration): boolean {
    return ts.isIdentifier(p.name) && p.name.text === "this";
}

function explicitThisParameter(node: ts.Node): ts.ParameterDeclaration | null {
    if (
        ts.isFunctionDeclaration(node) ||
        ts.isFunctionExpression(node) ||
        ts.isArrowFunction(node) ||
        ts.isMethodDeclaration(node) ||
        ts.isConstructorDeclaration(node)
    ) {
        return node.parameters.find(isThisParameter) ?? null;
    }
    return null;
}

/** Object-literal syntax owns ordinary methods and accessor closures. */
export function isOrdinaryObjectMember(node: ts.Node): node is ts.MethodDeclaration | ts.GetAccessorDeclaration | ts.SetAccessorDeclaration {
    return (ts.isMethodDeclaration(node) || ts.isGetAccessorDeclaration(node) ||
        ts.isSetAccessorDeclaration(node)) && !!node.parent && ts.isObjectLiteralExpression(node.parent);
}

/** Source class members share the ordinary callable/formal representation. */
export function isOrdinaryClassMember(node: ts.Node): node is ts.MethodDeclaration | ts.GetAccessorDeclaration | ts.SetAccessorDeclaration {
    return (ts.isMethodDeclaration(node) || ts.isGetAccessorDeclaration(node) || ts.isSetAccessorDeclaration(node)) &&
        !!node.parent && ts.isClassLike(node.parent) && !!node.body && !node.getSourceFile().isDeclarationFile;
}

/** Source formal syntax owns one value ABI for ordinary functions and
 * object/class members and constructors. External callbacks retain their
 * separate physical adapters where applicable. */
export function hasCanonicalValueFormals(node: ts.Node): boolean {
    return isOrdinaryObjectMember(node) || isOrdinaryClassMember(node) ||
        (ts.isFunctionDeclaration(node) || ts.isFunctionExpression(node) || ts.isArrowFunction(node) || ts.isConstructorDeclaration(node)) &&
            !!node.body && !node.getSourceFile().isDeclarationFile ||
        ts.isFunctionLike(node) && /\.[cm]?jsx?$/i.test(node.getSourceFile().fileName);
}

/** Ordinary object/class members and source functions receive the actual
 * runtime `this` even when the structural signature omits a this symbol.
 * Arrow functions retain their separate lexical activation binding. */
export function hasImplicitValueThis(node: ts.Node): boolean {
    if (isOrdinaryObjectMember(node) || isOrdinaryClassMember(node)) return true;
    if ((ts.isFunctionDeclaration(node) || ts.isFunctionExpression(node) || ts.isConstructorDeclaration(node)) && node.body &&
        !node.getSourceFile().isDeclarationFile) return true;
    if (!/\.[cm]?jsx?$/i.test(node.getSourceFile().fileName)) return false;
    return ts.isFunctionDeclaration(node) || ts.isFunctionExpression(node) ||
        ts.isMethodDeclaration(node) || ts.isGetAccessorDeclaration(node) || ts.isSetAccessorDeclaration(node);
}

/** Convert CType.kind to the tsc_key_kind_t enum used in runtime. */
export function keyKindOf(t: CType): number {
    switch (t.kind) {
        case "number": return 0;
        case "string": return 1;
        case "value": return 4;
        case "boolean": return 3;
        default: return 2; /* pointer — class, array, map, set */
    }
}

export function mapType(node: ts.Node, checker: ts.TypeChecker): CType {
    // For identifier references, prefer the DECLARED type over the narrowed
    // one so code like `const s: string | null = null; s ?? "x"` compiles
    // (the declared nullable domain has boxed storage, even when a reference
    // narrows to a concrete string or to Null).
    // Exception: if storage is the dynamic value type and TS has narrowed the
    // current reference to a concrete primitive/pointer type, use the narrowed
    // type. The emitter will insert the unbox bridge at that identifier read.
    if (ts.isIdentifier(node)) {
        const contextual = checker.getContextualType(node);
        if (contextual?.getCallSignatures().length) {
            try {
                return mapTsType(node, contextual, checker);
            } catch {
                // fall through to declared/current type
            }
        }
        const sym = checker.getSymbolAtLocation(node);
        if (sym && sym.valueDeclaration) {
            try {
                const declType = checker.getTypeOfSymbolAtLocation(
                    sym,
                    sym.valueDeclaration,
                );
                // If the declared type is valid (not just `null`), use it.
                if (
                    !(declType.flags & ts.TypeFlags.Null) &&
                    !(declType.flags & ts.TypeFlags.Undefined)
                ) {
                    const declCt = mapTsType(node, declType, checker);
                    if (declCt.kind === "value") {
                        const narrowedCt = mapTsType(
                            node,
                            checker.getTypeAtLocation(node),
                            checker,
                        );
                        if (
                            narrowedCt.kind === "number" ||
                            narrowedCt.kind === "boolean" ||
                            narrowedCt.kind === "string" ||
                            narrowedCt.kind === "array"
                        ) {
                            return narrowedCt;
                        }
                    }
                    return declCt;
                }
            } catch {
                // fall through
            }
        }
    }
    const t = checker.getTypeAtLocation(node);
    return mapTsType(node, t, checker);
}

export function mapTsType(node: ts.Node, t: ts.Type, checker: ts.TypeChecker): CType {
    const projection = sourceTypeProjections.at(-1);
    if (projection && !projectingSourceType) {
        projectingSourceType = true;
        let projected: CType | null;
        try { projected = projection(node, t); } finally { projectingSourceType = false; }
        if (projected) return projected;
    }
    const boundTypeParam = lookupTypeBinding(t, checker);
    if (boundTypeParam) return boundTypeParam;
    if (t.flags & ts.TypeFlags.TypeParameter) return T_VALUE;
    // Source-owned declarations take precedence over ambient intrinsic names.
    // A user class named Map/Date/etc. has its own physical owner and ABI.
    const nativeDeclaration = t.getSymbol()?.getDeclarations()?.find(declaration =>
        !declaration.getSourceFile().isDeclarationFile &&
        (ts.isClassLike(declaration) || ts.isInterfaceDeclaration(declaration)));
    if (nativeDeclaration && (ts.isClassLike(nativeDeclaration) || ts.isInterfaceDeclaration(nativeDeclaration))) {
        // The constructor value owns static descriptors; an instance alone
        // has the native aggregate layout. Keep typeof SourceClass boxed.
        if (ts.isClassLike(nativeDeclaration) && t.getConstructSignatures().length > 0) return T_VALUE;
        // An interface a struct cannot hold is an ordinary dynamic object.
        if (ts.isInterfaceDeclaration(nativeDeclaration) && !structInterface(nativeDeclaration, checker)) return T_VALUE;
        return classType(nativeTypeName(nativeDeclaration));
    }

    // Strip literal narrowings first.
    if (t.flags & ts.TypeFlags.BigIntLiteral) return T_BIGINT;
    if (t.flags & ts.TypeFlags.UniqueESSymbol) return T_SYMBOL;
    if (t.flags & ts.TypeFlags.NumberLiteral) return T_NUMBER;
    if (t.flags & ts.TypeFlags.StringLiteral) return T_STRING;
    if (t.flags & ts.TypeFlags.BooleanLiteral) return T_BOOLEAN;

    if (t.flags & ts.TypeFlags.BigInt) return T_BIGINT;
    if (t.flags & ts.TypeFlags.ESSymbol) return T_SYMBOL;
    if (t.flags & ts.TypeFlags.Number) return T_NUMBER;
    // A template literal type and a string mapping (Uppercase<T>) are strings.
    if (t.flags & ts.TypeFlags.StringLike) return T_STRING;
    if (t.flags & ts.TypeFlags.Boolean) return T_BOOLEAN;
    if (t.flags & ts.TypeFlags.EnumLike) return enumLikeTypeIsString(t) ? T_STRING : T_NUMBER;
    if (t.flags & ts.TypeFlags.Void) return T_VOID;
    if (t.flags & ts.TypeFlags.Undefined) return T_VALUE;
    if (t.flags & ts.TypeFlags.Null) return T_VALUE;
    if (t.flags & ts.TypeFlags.Never) return T_NEVER;
    if (t.flags & ts.TypeFlags.Unknown) return T_VALUE;
    if (t.flags & ts.TypeFlags.Any) return T_VALUE;

    // Primitive wrapper interfaces describe ordinary objects, whose shared
    // runtime representation retains [[PrimitiveData]] and object identity.
    const wrapperSymbol = t.getSymbol();
    if (wrapperSymbol && ["Number", "String", "Boolean", "BigInt", "Symbol"].includes(wrapperSymbol.getName()) &&
        (wrapperSymbol.getDeclarations() ?? []).some(declaration => declaration.getSourceFile().isDeclarationFile)) {
        return T_VALUE;
    }

    // Combined callable/constructable declaration interfaces retain their
    // ordinary runtime identity instead of narrowing to a callback-only ABI.
    {
        const sym = t.getSymbol();
        if (sym && t.getCallSignatures().length > 0 && t.getConstructSignatures().length > 0 &&
            (sym.getDeclarations() ?? []).some(decl => decl.getSourceFile().isDeclarationFile)) {
            return T_VALUE;
        }
    }

    if (t.isUnion()) {
        const parts = t.types;
        const allBool = parts.every(
            (p) => p.flags & (ts.TypeFlags.BooleanLiteral | ts.TypeFlags.Boolean),
        );
        if (allBool) return T_BOOLEAN;
        const allBigInt = parts.every(
            (p) => p.flags & (ts.TypeFlags.BigIntLiteral | ts.TypeFlags.BigInt),
        );
        if (allBigInt) return T_BIGINT;
        const allString = parts.every(
            (p) => p.flags & ts.TypeFlags.StringLike,
        );
        if (allString) return T_STRING;
        const allNumber = parts.every(
            (p) => p.flags & (ts.TypeFlags.NumberLiteral | ts.TypeFlags.Number),
        );
        if (allNumber) return T_NUMBER;
        // A nullable union is an ECMAScript value domain, not a pointer
        // sentinel. Preserve Null/Undefined through calls, fields, captures
        // and returns using the same boxed representation as other unions.
        if (parts.some(part => (part.flags &
            (ts.TypeFlags.Undefined | ts.TypeFlags.Null | ts.TypeFlags.Void)) !== 0)) return T_VALUE;
        if (parts.length > 1) return T_VALUE;
    }
    // An intersection is one value with every part's members: a branded
    // primitive (`string & { __brand: "Id" }`) is that primitive at run
    // time; any other intersection is an object, held as a dynamic value
    // like an object type literal.
    if (t.isIntersection()) {
        const primitive = (flags: ts.TypeFlags): boolean => t.types.some(part => (part.flags & flags) !== 0);
        const objects = t.types.every(part => (part.flags & (ts.TypeFlags.StringLike | ts.TypeFlags.NumberLike | ts.TypeFlags.BooleanLike | ts.TypeFlags.BigIntLike)) !== 0 || (part.flags & ts.TypeFlags.Object) !== 0);
        if (objects) {
            const kinds = [ts.TypeFlags.StringLike, ts.TypeFlags.NumberLike, ts.TypeFlags.BooleanLike, ts.TypeFlags.BigIntLike].filter(primitive);
            if (kinds.length === 1) return kinds[0] === ts.TypeFlags.StringLike ? T_STRING : kinds[0] === ts.TypeFlags.NumberLike ? T_NUMBER : kinds[0] === ts.TypeFlags.BooleanLike ? T_BOOLEAN : T_BIGINT;
        }
        return T_VALUE;
    }

    // A source tuple is an ordinary value List. Its annotations describe
    // positions without selecting a physical pair or limiting cardinality.
    if (checker.isTupleType(t)) return arrayType(T_VALUE);

    // Array<T> / T[]
    const arrayElem = getArrayElementType(t);
    if (arrayElem) {
        // Per-element nullish arms must remain tagged values. A pointer-only
        // codec cannot distinguish a missing capture from String("undefined").
        if (arrayElem.isUnion() && arrayElem.types.some(part =>
            !!(part.flags & (ts.TypeFlags.Undefined | ts.TypeFlags.Null | ts.TypeFlags.Void))))
            return arrayType(T_VALUE);
        return arrayType(mapTsType(node, arrayElem, checker));
    }

    const callSig =
        checker.getSignaturesOfType(t, ts.SignatureKind.Call)[0] ??
        t.getCallSignatures()[0];
    if (callSig) {
        let thisParamType: CType | undefined;
        if (callSig.thisParameter) {
            const decl = callSig.thisParameter.valueDeclaration ?? node;
            thisParamType = mapTsType(
                decl,
                checker.getTypeOfSymbolAtLocation(callSig.thisParameter, decl),
                checker,
            );
            if (thisParamType.kind === "void") {
                thisParamType = undefined;
            }
            if (thisParamType && thisParamType.kind !== "value" && thisParamType.kind !== "class" && thisParamType.kind !== "eventemitter" && thisParamType.kind !== "eventtarget") {
                unsupported(decl, "function this parameters are currently supported only as any/unknown, class instances, EventEmitter, or EventTarget");
            }
        } else {
            const signatureDeclaration = callSig.getDeclaration() ?? node;
            const decl = explicitThisParameter(signatureDeclaration);
            if (decl) {
                thisParamType = mapTsType(decl, checker.getTypeAtLocation(decl), checker);
                if (thisParamType.kind === "void") {
                    thisParamType = undefined;
                }
                if (thisParamType && thisParamType.kind !== "value" && thisParamType.kind !== "class" && thisParamType.kind !== "eventemitter" && thisParamType.kind !== "eventtarget") {
                    unsupported(decl, "function this parameters are currently supported only as any/unknown, class instances, EventEmitter, or EventTarget");
                }
            } else if (hasImplicitValueThis(signatureDeclaration)) {
                thisParamType = T_VALUE;
            }
        }
        const sourceOwner = callSig.getDeclaration();
        if (sourceOwner && ts.isFunctionLike(sourceOwner) && hasCanonicalValueFormals(sourceOwner)) {
            const parameters = sourceOwner.parameters.filter(parameter => !isThisParameter(parameter));
            const async = ts.canHaveModifiers(sourceOwner) &&
                ts.getModifiers(sourceOwner)?.some(modifier => modifier.kind === ts.SyntaxKind.AsyncKeyword);
            return functionType(parameters.map(parameter => parameter.dotDotDotToken ? arrayType(T_VALUE) : T_VALUE),
                async && !('asteriskToken' in sourceOwner && sourceOwner.asteriskToken) ? promiseType(T_VALUE) : T_VALUE,
                thisParamType, parameters.findIndex(parameter => !!parameter.dotDotDotToken));
        }
        const params = callSig.getParameters().map((param) => {
            const decl = param.valueDeclaration ?? node;
            return mapTsType(
                decl,
                checker.getTypeOfSymbolAtLocation(param, decl),
                checker,
            );
        });
        const restIndex = callSig.getParameters().findIndex(param =>
            !!param.valueDeclaration && ts.isParameter(param.valueDeclaration) && !!param.valueDeclaration.dotDotDotToken);
        return functionType(params, mapTsType(callSig.getDeclaration() ?? node, callSig.getReturnType(), checker), thisParamType, restIndex);
    }

    // Map<K, V>
    {
        const sym = t.getSymbol();
        if (sym?.getName() === "Map") {
            const tr = t as ts.TypeReference;
            const ta = tr.typeArguments;
            if (ta && ta.length >= 2) {
                return mapType_(
                    mapTsType(node, ta[0]!, checker),
                    mapTsType(node, ta[1]!, checker),
                );
            }
            return mapType_(T_VALUE, T_VALUE);
        }
        if (sym?.getName() === "Set") {
            const tr = t as ts.TypeReference;
            const ta = tr.typeArguments;
            if (ta && ta.length >= 1) {
                return setType(mapTsType(node, ta[0]!, checker));
            }
            return setType(T_VALUE);
        }
        if (sym?.getName() === "WeakMap" || sym?.getName() === "WeakSet") return T_VALUE;
        if (sym?.getName() === "WeakRef") return T_VALUE;
        if (sym?.getName() === "FinalizationRegistry") return T_VALUE;
        if (sym?.getName() === "Promise") {
            const tr = t as ts.TypeReference;
            const ta = tr.typeArguments;
            if (ta && ta.length >= 1) {
                return promiseType(mapTsType(node, ta[0]!, checker));
            }
            return promiseType(T_VALUE);
        }
        if (sym?.getName() === "PromiseWithResolvers") {
            const tr = t as ts.TypeReference;
            const ta = tr.typeArguments;
            return promiseResolverType(ta && ta.length >= 1 ? mapTsType(node, ta[0]!, checker) : T_VALUE);
        }
        if (sym?.getName() === "EventEmitter") return T_EVENT_EMITTER;
        if (sym?.getName() === "Event") return T_EVENT;
        if (sym?.getName() === "EventTarget") return T_EVENT_TARGET;
        if (["IteratorObject", "ArrayIterator", "RegExpStringIterator", "MapIterator", "SetIterator"].includes(sym?.getName() ?? "")) return T_VALUE;
        if (["IterableIterator", "Iterator", "Generator", "AsyncIterator", "AsyncIterableIterator", "AsyncGenerator"].includes(sym?.getName() ?? "")) {
            return T_VALUE;
        }
        if (sym?.getName() === "RegExp") return T_VALUE;
        if (sym?.getName() === "CryptoHash") return T_VALUE;
        if (sym?.getName() === "CryptoHmac") return T_VALUE;
        if (sym?.getName() === "URL") return T_URL;
        if (sym?.getName() === "URLSearchParams") return T_URL_SEARCH_PARAMS;
        if (sym?.getName() === "Date") return T_DATE;
        if (
            sym?.getName() === "Error" ||
            sym?.getName() === "TypeError" ||
            sym?.getName() === "RangeError" ||
            sym?.getName() === "SyntaxError" ||
            sym?.getName() === "ReferenceError" ||
            sym?.getName() === "EvalError" ||
            sym?.getName() === "URIError" ||
            sym?.getName() === "AggregateError" ||
            sym?.getName() === "SuppressedError"
        ) return T_VALUE;
        if (sym?.getName() === "Buffer") return T_BUFFER;
        if (sym?.getName() === "ArrayBuffer") return T_VALUE;
        if (sym?.getName() === "DataView") return T_VALUE;
        if (sym?.getName() === "TextEncoder") return T_VALUE;
        if (sym?.getName() === "TextDecoder") return T_VALUE;
        if (sym?.getName() === "FSStats") return T_FS_STATS;
        if (sym?.getName() === "FSDirent") return T_VALUE;
        if (sym?.getName() === "FSDirHandleEntry") return T_VALUE;
        if (sym?.getName() === "FSDir") return T_VALUE;
        if (sym?.getName() === "FSFileHandle") return T_VALUE;
        if (sym?.getName() === "DispatchQueue") return T_DISPATCH_QUEUE;
        if (sym?.getName() === "TemplateStringsArray") return arrayType(T_STRING);
        // Proxy instances are ordinary tagged runtime values.  The declaration
        // class exists only to give the checker a construct signature; it must
        // never become a generated `Proxy_t` C class.
        if (
            sym?.getName() === "Proxy" &&
            (sym.getDeclarations() ?? []).some((decl) => decl.getSourceFile().isDeclarationFile)
        ) return T_VALUE;
        if (sym?.getName() === "ProxyHandler") return T_VALUE;
        if (sym?.getName() === "SocketAddress") return T_VALUE;
        if (sym?.getName() === "SocketAddressInitOptions") return T_VALUE;
        if (sym?.getName() === "NetConnectOptions") return T_VALUE;
        if (sym?.getName() === "NetListenOptions") return T_VALUE;
        if (sym?.getName() === "ClassDecoratorContext") return T_VALUE;
        if (sym?.getName() === "ClassMethodDecoratorContext") return T_VALUE;
        if (sym?.getName() === "ClassFieldDecoratorContext") return T_VALUE;
        if (sym?.getName() === "ClassGetterDecoratorContext") return T_VALUE;
        if (sym?.getName() === "ClassSetterDecoratorContext") return T_VALUE;
    }

    // User-defined class or interface?
    const sym = t.getSymbol();
    if (sym) {
        const decls = sym.getDeclarations();
        if (decls) {
            for (const d of decls) {
                if (ts.isClassDeclaration(d) && d.name) {
                    return classType(nativeTypeName(d));
                }
                if (ts.isClassExpression(d) && d.name) {
                    return classType(nativeTypeName(d));
                }
                if (ts.isInterfaceDeclaration(d) && d.name) {
                    // Skip declarations from .d.ts (lib shims) - those are
                    // handled by runtime intercepts, not user-defined structs.
                    if (!d.getSourceFile().isDeclarationFile) {
                        // A struct holds exactly the required named data
                        // properties; an interface with any other member
                        // (an optional property, a method, an index, call
                        // or construct signature) describes an ordinary
                        // object, held as a dynamic value.
                        return structInterface(d, checker) ? classType(nativeTypeName(d)) : T_VALUE;
                    }
                }
                if (ts.isTypeLiteralNode(d)) {
                    return T_VALUE;
                }
            }
        }
    }
    if (checker.typeToString(t).startsWith("typeof import(")) {
        return T_VALUE;
    }
    if (t.flags & ts.TypeFlags.NonPrimitive) {
        return T_VALUE;
    }
    if (t.flags & ts.TypeFlags.Object) {
        return T_VALUE;
    }

    unsupported(node, `type not supported yet: ${checker.typeToString(t)}`);
}

function enumLikeTypeIsString(t: ts.Type): boolean {
    const declarations = t.symbol?.getDeclarations() ?? t.aliasSymbol?.getDeclarations() ?? [];
    const enumDecl = declarations.find(ts.isEnumDeclaration);
    if (!enumDecl) return false;
    if (enumDecl.members.length === 0) return false;
    return enumDecl.members.every((member) => member.initializer && ts.isStringLiteralLike(member.initializer));
}

function typeNamePart(t: CType): string {
    switch (t.kind) {
        case "array":
            return `array_${t.elem ? typeNamePart(t.elem) : "void"}`;
        case "entry":
            return `entry_${t.key ? typeNamePart(t.key) : "void"}_${t.elem ? typeNamePart(t.elem) : "void"}`;
        case "map":
            return `map_${t.key ? typeNamePart(t.key) : "void"}_${t.elem ? typeNamePart(t.elem) : "void"}`;
        case "set":
            return `set_${t.elem ? typeNamePart(t.elem) : "void"}`;
        case "promise":
            return `promise_${t.elem ? typeNamePart(t.elem) : "void"}`;
        case "eventemitter":
            return "eventemitter";
        case "fsstats":
            return "fsstats";
        case "class":
            return sanitizeTypeName(`class_${t.className ?? t.c}`);
        case "function":
            return sanitizeTypeName(
                `fn_${t.params?.map(typeNamePart).join("_") || "void"}_to_${t.ret ? typeNamePart(t.ret) : "void"}`,
            );
        case "value":
            return "value";
        default:
            return sanitizeTypeName(t.kind);
    }
}

function sanitizeTypeName(name: string): string {
    return name.replace(/[^A-Za-z0-9_]/g, "_");
}

function lookupTypeBinding(
    t: ts.Type,
    checker: ts.TypeChecker,
): CType | undefined {
    if (!(t.flags & ts.TypeFlags.TypeParameter)) return undefined;
    const name = t.getSymbol()?.getName() ?? checker.typeToString(t);
    for (let i = typeBindingStack.length - 1; i >= 0; i--) {
        const binding = typeBindingStack[i]!.get(name);
        if (binding) return binding;
    }
    return undefined;
}

/** If t is an Array<T>, return T. Otherwise undefined. */
export function getArrayElementType(t: ts.Type): ts.Type | undefined {
    // Array interfaces with additional own properties retain the array ABI.
    // Walk base types rather than adding a list of metadata-bearing names.
    const work = [t];
    const seen = new Set<ts.Type>();
    while (work.length) {
        const current = work.pop()!;
        if (seen.has(current)) continue;
        seen.add(current);
        const name = current.getSymbol()?.getName();
        if (name === "Array" || name === "ReadonlyArray") {
            const args = (current as ts.TypeReference).typeArguments;
            if (args?.length) return args[0];
        }
        for (const base of current.getBaseTypes() ?? []) work.push(base);
    }
    return undefined;
}

/** Whether an interface (and every interface it extends) has only required
 * properties with identifier names, the members a generated struct holds,
 * and redeclares no inherited property with another type. */
export function structInterface(declaration: ts.InterfaceDeclaration, checker: ts.TypeChecker, seen = new Set<ts.InterfaceDeclaration>()): boolean {
    if (seen.has(declaration)) return true;
    seen.add(declaration);
    for (const member of declaration.members) {
        if (!ts.isPropertySignature(member) || !member.name || !ts.isIdentifier(member.name) || member.questionToken) return false;
    }
    for (const clause of declaration.heritageClauses ?? []) for (const heritage of clause.types) {
        const symbol = checker.getSymbolAtLocation(heritage.expression);
        for (const base of symbol?.getDeclarations() ?? []) {
            if (ts.isInterfaceDeclaration(base) && !base.getSourceFile().isDeclarationFile && !structInterface(base, checker, seen)) return false;
        }
        // A struct extends its base's storage: a member redeclared with
        // another type (`value: number` then `value: any`) needs other storage.
        const baseType = checker.getTypeAtLocation(heritage);
        for (const member of declaration.members) {
            const own = member.name && checker.getSymbolAtLocation(member.name);
            const inherited = own && checker.getPropertyOfType(baseType, own.getName());
            if (own && inherited && checker.getTypeOfSymbolAtLocation(own, member) !== checker.getTypeOfSymbolAtLocation(inherited, heritage)) return false;
        }
    }
    return true;
}
