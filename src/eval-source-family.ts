import path from "node:path";
import ts from "typescript";

/** A source family: every String an eval argument may be, written as fixed
 * text and holes, each hole one UTF-16 code unit from a set of code units
 * (String.fromCharCode of one argument is exactly one code unit, ToUint16 of
 * ToNumber, whatever the number). PerformEval parses each member on its own;
 * the compiler partitions the members by how they parse (src/eval-source.ts,
 * sourceFamilyRequests) and compiles one eval code per class. A class whose
 * holes sit only in trivia or comments is its representative's code; a class
 * whose holes sit in a RegularExpressionLiteral's pattern builds that pattern
 * from the evaluated member's code units at run time (the parse unit of the
 * evaluation holds them, so functions the eval code creates read the same
 * units later). */
export type SourceFamilySegment = { readonly text: string } | { readonly units: readonly (readonly [number, number])[] };
export interface SourceFamily { readonly segments: readonly SourceFamilySegment[]; }

/** Members one family may have: one whole code-unit hole. A family with more
 * (two unbounded holes, say) stays an unresolved source. */
export const SOURCE_FAMILY_MEMBER_BOUND = 0x10000;
export const ALL_CODE_UNITS: readonly (readonly [number, number])[] = [[0, 0xffff]];

/** The sorted, merged inclusive ranges of a set of code units. */
export function codeUnitRanges(units: Iterable<number>): (readonly [number, number])[] {
    const sorted = [...new Set(units)].sort((left, right) => left - right), ranges: [number, number][] = [];
    for (const unit of sorted) {
        const last = ranges[ranges.length - 1];
        if (last && last[1] + 1 === unit) last[1] = unit; else ranges.push([unit, unit]);
    }
    return ranges;
}
function rangeSize(ranges: readonly (readonly [number, number])[]): number {
    let size = 0;
    for (const [low, high] of ranges) size += high - low + 1;
    return size;
}

/** Merges adjacent text, turns a one-unit hole into text and drops empty text. */
export function normalizeSourceFamily(segments: readonly SourceFamilySegment[]): SourceFamily {
    const result: SourceFamilySegment[] = [];
    for (const segment of segments) {
        const piece: SourceFamilySegment = "units" in segment && rangeSize(segment.units) === 1 ? { text: String.fromCharCode(segment.units[0]![0]) } : segment;
        if ("text" in piece) {
            if (!piece.text) continue;
            const last = result[result.length - 1];
            if (last && "text" in last) { result[result.length - 1] = { text: last.text + piece.text }; continue; }
        }
        result.push(piece);
    }
    return { segments: result };
}
export function sourceFamilyHasHoles(family: SourceFamily): boolean {
    return family.segments.some(segment => "units" in segment);
}
export function sourceFamilyKey(family: SourceFamily): string { return JSON.stringify(family.segments); }

/** The holes of a family with their UTF-16 offsets in every member. */
export function sourceFamilyHoles(family: SourceFamily): { readonly offset: number; readonly units: readonly (readonly [number, number])[]; readonly size: number }[] {
    const holes = [];
    let offset = 0;
    for (const segment of family.segments) {
        if ("text" in segment) { offset += segment.text.length; continue; }
        holes.push({ offset, units: segment.units, size: rangeSize(segment.units) });
        offset += 1;
    }
    return holes;
}
export function sourceFamilyLength(family: SourceFamily): number {
    let length = 0;
    for (const segment of family.segments) length += "text" in segment ? segment.text.length : 1;
    return length;
}
export function sourceFamilyMemberCount(family: SourceFamily): number {
    let count = 1;
    for (const hole of sourceFamilyHoles(family)) count *= hole.size;
    return count;
}
function unitAtRank(ranges: readonly (readonly [number, number])[], rank: number): number {
    for (const [low, high] of ranges) {
        if (rank <= high - low) return low + rank;
        rank -= high - low + 1;
    }
    throw new Error("source family rank outside its code-unit set");
}
/** Member `index` (mixed radix over the holes, the last hole fastest): its
 * text and the code unit at each hole. */
export function sourceFamilyMember(family: SourceFamily, index: number): { readonly text: string; readonly units: readonly number[] } {
    const holes = sourceFamilyHoles(family), ranks = new Array<number>(holes.length);
    for (let hole = holes.length - 1; hole >= 0; hole--) { ranks[hole] = index % holes[hole]!.size; index = Math.floor(index / holes[hole]!.size); }
    const units = holes.map((hole, position) => unitAtRank(hole.units, ranks[position]!));
    let text = "", hole = 0;
    for (const segment of family.segments) text += "text" in segment ? segment.text : String.fromCharCode(units[hole++]!);
    return { text, units };
}

/** One class of a family's members: the member-index ranges it covers and,
 * in its representative's eval code, each RegularExpressionLiteral whose
 * pattern holds a hole and each Identifier a var declaration declares whose
 * name holds one (by preorder ordinal among the literals or identifiers),
 * as code units with a hole written -(hole index + 1). */
export interface EvalSourceFamilyClass {
    readonly key: string;
    readonly family: SourceFamily;
    readonly members: readonly (readonly [number, number])[];
    readonly regexps: readonly { readonly ordinal: number; readonly pattern: readonly number[] }[];
    readonly identifiers: readonly { readonly ordinal: number; readonly pattern: readonly number[] }[];
}

const familyEntries = new Map<string, EvalSourceFamilyClass>();
/** Record the family class an eval entry file compiles. */
export function setEvalSourceFamilyClass(file: string, family: EvalSourceFamilyClass): void { familyEntries.set(path.resolve(file), family); }
export function evalSourceFamilyClass(file: string): EvalSourceFamilyClass | undefined { return familyEntries.get(path.resolve(file)); }

/** The RegularExpressionLiterals of a source in preorder. */
export function regularExpressionLiteralsInOrder(source: ts.SourceFile): ts.RegularExpressionLiteral[] {
    const literals: ts.RegularExpressionLiteral[] = [], pending: ts.Node[] = [source];
    while (pending.length) {
        const node = pending.pop()!;
        if (ts.isRegularExpressionLiteral(node)) { literals.push(node); continue; }
        const children: ts.Node[] = [];
        ts.forEachChild(node, child => { children.push(child); });
        for (let index = children.length - 1; index >= 0; index--) pending.push(children[index]!);
    }
    return literals;
}
/** The Identifiers of a source in preorder. */
export function identifiersInOrder(source: ts.SourceFile): ts.Identifier[] {
    const identifiers: ts.Identifier[] = [], pending: ts.Node[] = [source];
    while (pending.length) {
        const node = pending.pop()!;
        if (ts.isIdentifier(node)) { identifiers.push(node); continue; }
        const children: ts.Node[] = [];
        ts.forEachChild(node, child => { children.push(child); });
        for (let index = children.length - 1; index >= 0; index--) pending.push(children[index]!);
    }
    return identifiers;
}
/** The text of a pattern for one member's hole code units. */
export function familyPatternText(pattern: readonly number[], units: readonly number[]): string {
    return String.fromCharCode(...pattern.map(unit => unit < 0 ? units[-unit - 1]! : unit));
}
const identifierOrdinals = new WeakMap<ts.SourceFile, Map<ts.Node, number>>();
/** For the declared name of a var in a family class's eval code whose name
 * holds a hole: its code units, holes written -(hole index + 1). */
export function familyIdentifierName(node: ts.Identifier): readonly number[] | undefined {
    const source = node.getSourceFile(), family = evalSourceFamilyClass(source.fileName);
    if (!family || !family.identifiers.length) return undefined;
    let ordinals = identifierOrdinals.get(source);
    if (!ordinals) { ordinals = new Map(identifiersInOrder(source).map((identifier, index) => [identifier, index])); identifierOrdinals.set(source, ordinals); }
    const ordinal = ordinals.get(node);
    return family.identifiers.find(identifier => identifier.ordinal === ordinal)?.pattern;
}
/** For each var declaration of a family class whose name holds a hole (by
 * its identifier ordinal): every name it declares over the class's members. */
export function familyDeclaredNames(family: EvalSourceFamilyClass): Map<number, Set<string>> {
    const names = new Map(family.identifiers.map(identifier => [identifier.ordinal, new Set<string>()]));
    if (!family.identifiers.length) return names;
    for (const [low, high] of family.members) for (let index = low; index <= high; index++) {
        const { units } = sourceFamilyMember(family.family, index);
        for (const identifier of family.identifiers) names.get(identifier.ordinal)!.add(familyPatternText(identifier.pattern, units));
    }
    return names;
}
const literalOrdinals = new WeakMap<ts.SourceFile, Map<ts.Node, number>>();
/** For a RegularExpressionLiteral of a family class's eval code whose pattern
 * holds a hole: its pattern code units, holes written -(hole index + 1). */
export function familyRegExpPattern(node: ts.RegularExpressionLiteral): readonly number[] | undefined {
    const source = node.getSourceFile(), family = evalSourceFamilyClass(source.fileName);
    if (!family || !family.regexps.length) return undefined;
    let ordinals = literalOrdinals.get(source);
    if (!ordinals) { ordinals = new Map(regularExpressionLiteralsInOrder(source).map((literal, index) => [literal, index])); literalOrdinals.set(source, ordinals); }
    const ordinal = ordinals.get(node);
    return family.regexps.find(regexp => regexp.ordinal === ordinal)?.pattern;
}
