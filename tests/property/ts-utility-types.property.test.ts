import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript's standard utility types (Partial, Required, Readonly, Pick,
 * Omit, Exclude, Extract, NonNullable, Parameters, ConstructorParameters,
 * ReturnType, InstanceType, ThisParameterType, OmitThisParameter, ThisType,
 * NoInfer, PropertyKey and the Uppercase, Lowercase, Capitalize and
 * Uncapitalize intrinsics) are types only: each partition annotates values
 * with one and uses them. ReadonlyMap and ReadonlySet are read-only views:
 * a Map or Set, or any object with their members, held as a dynamic value. The compiled program must print what Node prints
 * for the TypeScript transpilation; the stress is a chain of 48 aliases
 * alternating Readonly<Partial<…>> and Required<…> over one interface
 * (TypeScript reports a chain of 64 as excessively deep, TS2589). */

const chain=Array.from({length:48},(_,index)=>index===0?'type T0 = Point;':`type T${index} = ${index%2?`Readonly<Partial<T${index-1}>>`:`Required<T${index-1}>`};`).join('\n');
const source=`
interface Point { x: number; y: number }
const partial: Partial<Point> = { x: 1 };
console.log("partial:" + partial.x + (partial.y ?? "none"));
const required: Required<Partial<Point>> = { x: 2, y: 3 };
console.log("required:" + (required.x + required.y));
const frozen: Readonly<Point> = { x: 4, y: 5 };
console.log("readonly:" + (frozen.x * frozen.y));
const picked: Pick<Point, "x"> = { x: 6 };
const omitted: Omit<Point, "x"> = { y: 7 };
console.log("pick-omit:" + picked.x + omitted.y);
type Kind = "a" | "b" | "c";
const notA: Exclude<Kind, "a"> = "b";
const onlyA: Extract<Kind, "a" | "z"> = "a";
console.log("exclude-extract:" + notA + onlyA);
function maybe(flag: boolean): string | null { return flag ? "v" : null; }
const sure: NonNullable<ReturnType<typeof maybe>> = maybe(true)!;
console.log("nonnullable:" + sure.toUpperCase());
function add(a: number, b: string): string { return a + b; }
const args: Parameters<typeof add> = [1, "x"];
console.log("parameters:" + add(...args));
class Box { constructor(public v: number, public w: string) {} }
const ctorArgs: ConstructorParameters<typeof Box> = [8, "w"];
const box: InstanceType<typeof Box> = new Box(...ctorArgs);
console.log("constructor:" + box.v + box.w);
const upper: Uppercase<"abc"> = "ABC";
const cap: Capitalize<"word"> = "Word";
const lower: Lowercase<"XY"> = "xy";
const uncap: Uncapitalize<"Zed"> = "zed";
console.log("intrinsic:" + upper + cap + lower + uncap);
const key: PropertyKey = "k";
const record: Record<PropertyKey, number> = { [key]: 9 };
console.log("propertykey:" + record.k);
function first<T>(items: T[], fallback: NoInfer<T>): T { return items[0] ?? fallback; }
console.log("noinfer:" + first([1, 2], 0) + first<number>([], 5));
function method(this: { n: number }, m: number): number { return this.n + m; }
const bound: OmitThisParameter<typeof method> = method.bind({ n: 10 });
console.log("omit-this:" + bound(1));
const config = { get(): number { return this.base * 2; }, base: 21 } as { get(): number; base: number } & ThisType<{ base: number }>;
console.log("thistype:" + config.get());
const source = new Map<string, number>([["a", 1], ["b", 2]]);
const view: ReadonlyMap<string, number> = source;
let total = 0; view.forEach((value, key) => { total += value; });
console.log("map:" + view.size + view.get("a") + view.has("z") + [...view.keys()].join("") + total);
for (const [key, value] of view) console.log("entry:" + key + value);
function sum(m: ReadonlyMap<string, number>): number { let s = 0; for (const v of m.values()) s += v; return s; }
console.log("param:" + sum(source));
const set: ReadonlySet<number> = new Set([1, 2, 3]);
console.log("set:" + set.size + set.has(2) + [...set].join(",") + [...set.union(new Set([4]))].join(","));
class Fake implements ReadonlyMap<string, number> {
  readonly size = 1;
  get(key: string) { return key === "k" ? 9 : undefined; }
  has(key: string) { return key === "k"; }
  keys() { return new Map([["k", 9]]).keys(); }
  values() { return new Map([["k", 9]]).values(); }
  entries() { return new Map([["k", 9]]).entries(); }
  forEach(cb: (value: number, key: string, map: ReadonlyMap<string, number>) => void) { cb(9, "k", this); }
  [Symbol.iterator]() { return this.entries(); }
}
console.log("custom:" + sum(new Fake()) + new Fake().get("k"));
${chain}
const deep: T47 = { x: 11, y: 12 };
console.log("stress:" + ((deep.x ?? 0) + (deep.y ?? 0)));
`;

test('utility types are types only',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-utility-types-'));
 try{
  const referenceFile=path.join(temporary,'reference.cjs');
  await fs.writeFile(referenceFile,ts.transpileModule(source,{compilerOptions:{target:ts.ScriptTarget.ES2022,module:ts.ModuleKind.CommonJS}}).outputText);
  const reference=nodeReferenceSync(['node',referenceFile],{stdout:'pipe',stderr:'pipe',timeout:30_000});
  expect({exitCode:reference.exitCode,stderr:reference.stderr.toString()}).toEqual({exitCode:0,stderr:''});
  const entry=path.join(temporary,'main.ts'),output=path.join(temporary,'program'),diagnostics:string[]=[];
  await fs.writeFile(entry,source);
  const result=await compile({entry,output,buildDir:path.join(temporary,'build'),diagnosticWriter:message=>diagnostics.push(message)});
  expect({exitCode:result.exitCode,diagnostics:diagnostics.join('')}).toEqual({exitCode:0,diagnostics:''});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:30_000});
  expect({exitCode:native.exitCode,stderr:native.stderr.toString()}).toEqual({exitCode:0,stderr:''});
  expect(native.stdout.toString()).toBe(reference.stdout.toString());
 }finally{await fs.rm(temporary,{recursive:true,force:true});}
},600_000);
