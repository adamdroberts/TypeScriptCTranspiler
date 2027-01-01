import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {evaluatedByNode} from './eval-rounds';

/* A data property that is non-writable and non-configurable from its
 * creation never changes and is never deleted (ES2026 6.1.7.3 invariants).
 * [[Set]] of its key on the owner, or on an object that inherits it
 * without an own property of that key, finds it and stores nothing
 * (OrdinarySetWithOwnDescriptor, 10.1.9.2 step 2.a). Builtins own many:
 * Number's and Math's value properties (21.1.2, 21.3.1), a builtin
 * constructor's `prototype` (e.g. 23.1.2.4), Function.prototype's
 * @@hasInstance (20.2.3.6), a String object's `length` and index keys
 * (10.4.3), and %GeneratorFunction%'s `prototype` (27.3.2.2). */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source))[0]?.choices??null;

const owners:readonly [string,string][]=[
 ['Number','"MAX_VALUE"'],
 ['Math','"PI"'],
 ['Array','"prototype"'],
 ['Promise','"prototype"'],
 ['Function.prototype','Symbol.hasInstance'],
 ['Object("ab")','"length"'],
 ['Object("ab")','"1"'],
 ['Object.getPrototypeOf(function* () {}).constructor','"prototype"'],
];
// The owner itself, an object inheriting from it, and (for
// @@hasInstance) a function, which inherits it from Function.prototype.
const bases:readonly ((owner:string)=>string)[]=[owner=>owner,owner=>`Object.create(${owner})`];
const stores=['T[K] = f;','"use strict"; try { T[K] = f; } catch (e) {}','Reflect.set(T, K, f);'];

test('a store to a permanent read-only property stores nothing',()=>{
 const cases=[...owners.flatMap(([owner,key])=>bases.map(base=>[base(owner),key] as const)),['function () {}','Symbol.hasInstance'] as const];
 const programs=cases.flatMap(([target,key])=>stores.map(store=>({target,key,store,source:`var s = "a;";\nvar T = ${target};\nvar K = ${key};\nvar f = function () { s = "b;"; };\n(function () { ${store} })();\ntry { T[K](); } catch (e) {}\ntry { new T[K](); } catch (e) {}\neval(s);\n`})));
 // The reference is Node: Bun's vm stores through an inherited String
 // object index.
 expect(evaluatedByNode(programs.map(entry=>entry.source))).toEqual(programs.map(()=>['a;']));
 for(const {target,key,store,source} of programs)expect({target,key,store,admitted:choices(source)}).toEqual({target,key,store,admitted:['a;']});
},900_000);

// A read-only property that may be configurable, or that a program
// defined, can change: the analysis keeps the store possible.
test('a configurable or program-defined read-only property stays open',()=>{
 const cases:readonly [string,string,string][]=[
  ['var T = Object.defineProperty({}, "k", {value: 1, writable: false, configurable: true});\nObject.defineProperty(T, "k", {writable: true});','"k"','b;'],
  ['var T = Object.defineProperty({}, "k", {value: 1, writable: false, configurable: false});','"k"','a;'],
  ['var T = Object.create(Map.prototype);','Symbol.toStringTag','a;'],
  ['var T = function () {};\nObject.defineProperty(T, "name", {writable: true});','"name"','b;'],
 ];
 const sources=cases.map(([setup,key])=>`var s = "a;";\n${setup}\nvar K = ${key};\nvar f = function () { s = "b;"; };\nT[K] = f;\ntry { T[K](); } catch (e) {}\neval(s);\n`);
 expect(evaluatedByNode(sources)).toEqual(cases.map(([,,expected])=>[expected]));
 for(const [index,source] of sources.entries()){
  const admitted=choices(source),expected=cases[index]![2];
  expect({source,covered:admitted===null||admitted.includes(expected)}).toEqual({source,covered:true});
 }
},900_000);
