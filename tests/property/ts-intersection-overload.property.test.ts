import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript intersection types and overloaded functions in typed code.
 * An intersection is one value with every part's members: object and
 * interface intersections are objects, and a branded primitive
 * (`string & {__brand}`) is that primitive at run time, so its primitive
 * operations stay direct. An overloaded function is emitted from its
 * implementation (the declaration with a body); a reference to it (passed as
 * a callback) calls that implementation with its own receiver convention,
 * whatever the first overload signature says. Each partition prints, and
 * the compiled program must print what Node prints for the TypeScript
 * transpilation; the stress is 64 intersected interfaces and 64 overloads. */

const parts=Array.from({length:64},(_,index)=>`interface I${index} { v${index}: number }`).join('\n');
const intersected=`type All = ${Array.from({length:64},(_,index)=>`I${index}`).join(' & ')};
const all = {${Array.from({length:64},(_,index)=>`v${index}: ${index}`).join(', ')}} as All;
console.log("stress-intersection:" + (all.v0 + all.v63));`;
const overloads=`${Array.from({length:64},(_,index)=>`function many(x: ${index%2?'number':'string'}, tag: ${index}): string;`).join('\n')}
function many(x: any, tag: number): string { return String(x) + ":" + tag; }
console.log("stress-overload:" + many("a", 0) + "," + many(1, 63));`;

const source=`
type ObjectBoth = { k: number } & { j: number };
const ob: ObjectBoth = { k: 1, j: 2 };
console.log("object:" + (ob.k + ob.j));
interface A { a: number } interface B { b: string }
const ab: A & B = { a: 3, b: "x" };
console.log("interface:" + ab.a + ab.b);
function param(x: { a: number } & { b: string }): string { return x.b + x.a; }
console.log("param:" + param({ a: 1, b: "z" }));
type Id = string & { readonly __brand: "Id" };
const id = "abc" as Id;
console.log("brand-string:" + id.toUpperCase() + id.length);
type Meters = number & { readonly __unit: "m" };
const m = 5 as Meters;
console.log("brand-number:" + (m * 2));
type Big = bigint & { readonly __big: true };
const big = 7n as Big;
console.log("brand-bigint:" + (big * 3n));
function over(x: number): number;
function over(x: string): string;
function over(x: any) { return x; }
console.log("overload-direct:" + over("s") + over(4));
const viaReference = [1, 2].map(over as (x: number) => number);
console.log("overload-reference:" + viaReference.join(","));
function typed(x: string): string;
function typed(x: number): string;
function typed(x: string | number): string { return "t" + x; }
console.log("overload-typed:" + ["a", "b"].map(typed as (x: string) => string).join(","));
${parts}
${intersected}
${overloads}
`;

test('intersection types and overloaded functions compile and run like the TypeScript transpilation',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-intersection-'));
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
