import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {nodeReferenceSync} from './node-reference';

/* %Object% and %Reflect% own exactly the members ES2026 20.1.2 and 28.1
 * list, every one a data property, and like every built-in function object
 * (10.3) they are ordinary objects: [[GetOwnProperty]],
 * [[DefineOwnProperty]], [[Set]] and [[Delete]] run no code for any key.
 * A property descriptor (FromPropertyDescriptor, 6.2.6.4) is either a data
 * descriptor (value, writable) or an accessor descriptor (get, set), never
 * both, and OrdinaryGetOwnProperty (10.1.5.1) of an accessor runs no code.
 * The Object and Reflect statics never use their this value.
 *
 * The analysis follows those facts for every builtin whose own keys are
 * closed: a descriptor query or definition under an unknown key, a copy of
 * an accessor descriptor under an unknown key, and a static call with an
 * object receiver stay exact, while a program definition under the key
 * stays visible. One loop replaces and restores every Object and Reflect
 * static through descriptor round trips and stays exact and fast. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
/** What eval receives in each program, run by the Node reference. */
function evaluated(sources:readonly string[]):string[][] {
 const script='const fs=require("node:fs");const sources=JSON.parse(fs.readFileSync(0,"utf8"));fs.writeSync(1,JSON.stringify(sources.map(source=>{const seen=[];new Function("eval","print",source)(value=>{seen.push(value);},()=>{});return seen;})));';
 const reference=nodeReferenceSync(['node','-e',script],{stdin:new TextEncoder().encode(JSON.stringify(sources)),stdout:'pipe',stderr:'pipe',timeout:120_000});
 expect({exitCode:reference.exitCode,stderr:reference.stderr.toString()}).toEqual({exitCode:0,stderr:''});
 return JSON.parse(reference.stdout.toString());
}
function exact(sources:readonly string[]):void {
 const actual=evaluated(sources);
 const results=sources.map((source,index)=>({source,choices:proposed(source)}));
 expect(results).toEqual(sources.map((source,index)=>({source,choices:[actual[index]!]})));
}

// A constructor, a namespace object, a global function and a TypedArray
// constructor: the builtins whose own keys the analysis closes.
const OWNERS:readonly string[]=['Object','Reflect','parseInt','Uint8Array'];
const UNKNOWN_KEY='String(Math.random())';

test('a descriptor query under an unknown key on a closed builtin finds only its data members',()=>{
 exact(OWNERS.flatMap(owner=>[
  `var s = "a;"; const d = Object.getOwnPropertyDescriptor(${owner}, ${UNKNOWN_KEY}); if (d && (d.get || d.set)) s = "p;"; eval(s);`,
  `var s = "a;"; for (const key of Reflect.ownKeys(${owner})) { const d = Object.getOwnPropertyDescriptor(${owner}, key); if (d.get || d.set) s = "p;"; } eval(s);`,
 ]));
});

test('a definition under an unknown key on a closed builtin runs no code',()=>{
 exact(OWNERS.map(owner=>`var s = "a;"; const d = {value: 1, writable: true, configurable: true}; Object.defineProperty(${owner}, ${UNKNOWN_KEY}, d); if (d.get) s = "p;"; eval(s);`));
});

test('a program accessor on a closed builtin stays visible under an unknown key',()=>{
 const results:{source:string;covered:boolean}[]=[];
 for(const owner of OWNERS){
  const source=`var s = "a;"; const key = ${UNKNOWN_KEY}; Object.defineProperty(${owner}, key, {configurable: true, get() { return "2;"; }}); const d = Object.getOwnPropertyDescriptor(${owner}, key); if (d && d.get) s = d.get(); eval(s);`;
  const actual=evaluated([source])[0]!,choices=proposed(source)[0];
  results.push({source,covered:actual.length===1&&actual[0]==='2;'&&!!choices&&choices.includes('2;')&&choices.includes('a;')});
 }
 expect(results).toEqual(results.map(({source})=>({source,covered:true})));
});

test('an accessor copied under an unknown key is an accessor descriptor',()=>{
 exact([
  `var s = "a;"; const o = {}; Object.defineProperty(o, "a", {configurable: true, get() { return "p;"; }}); Object.defineProperty(o, ${UNKNOWN_KEY}, Object.getOwnPropertyDescriptor(o, ${UNKNOWN_KEY}) ?? {value: 0}); eval(s);`,
  `var s = "a;"; const o = {}; Object.defineProperty(o, ${UNKNOWN_KEY}, {configurable: true, get() { return "p;"; }}); const d = Object.getOwnPropertyDescriptor(o, ${UNKNOWN_KEY}) ?? {value: 0}; Object.defineProperty({}, "x", d); eval(s);`,
 ]);
 const source=`var s = "a;"; const o = {}, key = ${UNKNOWN_KEY}; Object.defineProperty(o, key, {configurable: true, get() { return "2;"; }}); const d = Object.getOwnPropertyDescriptor(o, key); if (d && d.get) s = d.get(); eval(s);`;
 const choices=proposed(source)[0];
 expect({source,actual:evaluated([source])[0],covered:!!choices&&choices.includes('2;')}).toEqual({source,actual:['2;'],covered:true});
});

test('an Object or Reflect static leaves its receiver unwritten',()=>{
 exact(['Object','Reflect'].map(owner=>`var s = "a;"; const holder = {s: "a;"}; for (const key of Reflect.ownKeys(${owner})) { const member = ${owner}[key]; if (typeof member !== "function") continue; try { member.call(holder, [], (x) => x); } catch {} } eval(holder.s);`));
});

test('every Object and Reflect static replaced and restored through descriptors',()=>{
 const loop=(call:boolean)=>[
  'var s = "a;";',
  'const marker = {token: 17};',
  'const define = Object.defineProperty, getDescriptor = Object.getOwnPropertyDescriptor, ownKeys = Reflect.ownKeys;',
  'for (const owner of [Object, Reflect])',
  ' for (const key of ownKeys(owner)) {',
  '  const descriptor = getDescriptor(owner, key);',
  '  if (typeof descriptor.value !== "function") continue;',
  '  define(owner, key, {...descriptor, value: function (...actual) { if (this !== owner || actual.length !== 3) throw "activation"; return marker; }});',
  call?'  if (owner[key](marker, undefined, marker) !== marker) throw "result";':'',
  '  define(owner, key, descriptor);',
  ' }',
  'eval(s);',
 ].join('\n');
 const started=performance.now();
 exact([loop(false),loop(true)]);
 expect(performance.now()-started).toBeLessThan(20_000);
});
