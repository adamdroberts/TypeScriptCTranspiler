import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {nodeReferenceSync} from './node-reference';

/* Only the constructors ES2026 gives a `get [%Symbol.species%]` own an
 * @@species property: Array (23.1.2.5), %TypedArray% (23.2.2.4), Map
 * (24.1.2.3), Set (24.2.3.2), ArrayBuffer (25.1.5.3), SharedArrayBuffer
 * (25.2.4.2), Promise (27.2.4.9) and RegExp (22.2.5.2). Every other
 * ECMA-262 constructor, global function and namespace object owns none, so
 * its [[Get]] of @@species continues on its [[Prototype]] (%Function.prototype%
 * or %Object.prototype%), where only a program's definition can answer.
 *
 * ArraySpeciesCreate (10.4.2.3) reads `C[@@species]` when an Array's
 * "constructor" is such an object: undefined there selects ArrayCreate, so
 * nothing is constructed. Each generated program reads @@species on one of
 * those builtins directly, through ArraySpeciesCreate, after a program
 * definition on the builtin itself, and after one on its prototype. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
/** What eval receives in each program, run by the Node reference. */
function evaluated(sources:readonly string[]):string[][] {
 // A fresh Realm per program: a definition on a shared intrinsic stays
 // in its own program.
 const script='const fs=require("node:fs"),vm=require("node:vm");const sources=JSON.parse(fs.readFileSync(0,"utf8"));fs.writeSync(1,JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source,{eval:value=>{seen.push(value);}});return seen;})));';
 const reference=nodeReferenceSync(['node','-e',script],{stdin:new TextEncoder().encode(JSON.stringify(sources)),stdout:'pipe',stderr:'pipe',timeout:120_000});
 expect({exitCode:reference.exitCode,stderr:reference.stderr.toString()}).toEqual({exitCode:0,stderr:''});
 return JSON.parse(reference.stdout.toString());
}
function exact(sources:readonly string[]):void {
 const actual=evaluated(sources);
 const results=sources.map(source=>({source,choices:proposed(source)}));
 expect(results).toEqual(sources.map((source,index)=>({source,choices:[actual[index]!]})));
}

/** Each program's proposals are finite and include what eval receives. */
function covered(sources:readonly string[]):void {
 const actual=evaluated(sources);
 const results=sources.map((source,index)=>{const choices=proposed(source)[0];return {source,covered:actual[index]!.length===1&&!!choices&&choices.includes(actual[index]![0]!)};});
 expect(results).toEqual(sources.map(source=>({source,covered:true})));
}

// Constructors, global functions and namespace objects of ECMA-262 that own
// no @@species.
const OWNERS:readonly string[]=['Object','Function','String','Number','Boolean','BigInt','Symbol','Proxy','Date','DataView','Iterator',
 'WeakMap','WeakSet','WeakRef','FinalizationRegistry','Error','TypeError','RangeError','AggregateError','SuppressedError',
 'parseInt','isNaN','encodeURIComponent','Math','JSON','Reflect','Atomics'];
const PROTOTYPE:Readonly<Record<string,string>>={Math:'Object.prototype',JSON:'Object.prototype',Reflect:'Object.prototype',Atomics:'Object.prototype'};
const prototypeOf=(owner:string):string=>PROTOTYPE[owner]??'Function.prototype';

test('a builtin without a species getter owns no @@species',()=>{
 exact(OWNERS.map(owner=>`eval(typeof ${owner}[Symbol.species] === "undefined" ? "a;" : "b;");`));
});

test('ArraySpeciesCreate over such a constructor creates a plain Array',()=>{
 exact(OWNERS.map(owner=>`var s = "a;"; var o = [1, 2]; o.constructor = ${owner}; try { o.map(function (x) { return x; }); } catch (e) { s = "t;"; } eval(s);`));
});

test('a program @@species on the builtin or its prototype stays visible',()=>{
 covered(OWNERS.flatMap(owner=>[
  `var s = "a;"; Object.defineProperty(${owner}, Symbol.species, {configurable: true, value: function () { s = "b;"; return []; }}); var o = [1]; o.constructor = ${owner}; try { o.map(function (x) { return x; }); } catch (e) { s = "t;"; } eval(s);`,
  `Object.defineProperty(${prototypeOf(owner)}, Symbol.species, {configurable: true, value: "p;"}); eval(${owner}[Symbol.species]);`,
 ]));
});
