import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Object.getOwnPropertyDescriptors (ES2026 20.1.2.9) of a Proxy reads its
 * [[OwnPropertyKeys]] (10.5.11: the ownKeys trap, or the target's keys when
 * the handler has none) and then, per key, its [[GetOwnProperty]] (10.5.5:
 * the getOwnPropertyDescriptor trap, or the target's descriptor). A key
 * whose descriptor is undefined is skipped. The keys and descriptors the
 * traps return are the result's members: the trap values, the target's
 * values and the traps' effects reach eval, and nothing else does. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 try{vm.runInContext(source,context);}catch{}
 return typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source))[0]?.choices??null;

/* The handler's ownKeys trap lists `listed` (absent: the target's keys);
 * its getOwnPropertyDescriptor trap answers a configurable data descriptor
 * whose value names the key, or undefined for keys outside `answered`
 * (absent: the target's descriptor). The target owns `owned`, each holding
 * a value naming the key. */
function source(owned:readonly string[],listed:readonly string[]|null,answered:readonly string[]|null,observe:(names:readonly string[])=>string):string {
 const target='{'+owned.map(name=>`${name}: "${name}t;"`).join(', ')+'}';
 const traps:string[]=[];
 if(listed)traps.push(`ownKeys() { return [${listed.map(name=>`"${name}"`).join(', ')}]; }`);
 if(answered)traps.push(`getOwnPropertyDescriptor(t, k) { s += "g" + k + ";"; if ([${answered.map(name=>`"${name}"`).join(', ')}].indexOf(k) < 0) return undefined; return {value: k + "h;", writable: true, enumerable: true, configurable: true}; }`);
 const names=[...new Set([...owned,...listed??[],...answered??[]])];
 return `var s = "";\nvar p = new Proxy(${target}, {${traps.join(', ')}});\nvar d = Object.getOwnPropertyDescriptors(p);\n${observe(names)}\n`;
}
const observations:readonly [string,(names:readonly string[])=>string][]=[
 ['values',names=>`eval(${names.map(name=>`(d.${name} ? d.${name}.value : "${name}-;")`).join(' + ')} + ";");`],
 ['keys',()=>`eval(Object.keys(d).length + ";");`],
 ['effects',()=>`eval(s + ";");`],
];
const keyLists:readonly (readonly string[])[]=[[],['a'],['a','b'],['a','b','c','e','f','g','h','i']];

/* Exact: the keys come from an ownKeys trap's literal List or from the
 * target, and each descriptor from the target. Covered: a
 * getOwnPropertyDescriptor trap's parameter holds every key it is called
 * with, and its effects run once per key, so a trap that branches on its
 * key, or appends to a shared string, need only be included. */
test('a Proxy\'s descriptors are its traps\' or its target\'s',()=>{
 for(const owned of keyLists)for(const listed of [null,...keyLists])for(const answered of [null,owned,keyLists[3]!]){
  if(answered&&listed===null&&answered!==owned)continue;
  for(const [label,observe] of observations){
   const text=source(owned,listed,answered,observe),expected=oracle(text);
   if(expected===null)continue;
   const admitted=choices(text);
   if(answered===null&&label!=='effects')expect({text,label,admitted}).toEqual({text,label,admitted:[expected]});
   else expect({text,label,covered:admitted===null||admitted.includes(expected)}).toEqual({text,label,covered:true});
  }
 }
},900_000);

/* A trap called with one key (the target's, or the one an ownKeys trap
 * lists) answers for that key only: the descriptor it returns is completed
 * (CompletePropertyDescriptor, 6.2.6.6) and returned as
 * FromPropertyDescriptor's object (6.2.6.4), whose keys are exactly the
 * complete descriptor's fields, in their order. */
test('a trap called with each key answers for that key',()=>{
 const results=[
  'return {value: k + "h;", writable: true, enumerable: true, configurable: true};',
  'return {value: k + "h;", configurable: true};',
  'return {get: function () { return k; }, configurable: true};',
  'return {set: function (v) {}, enumerable: true, configurable: true};',
 ];
 const observations=['d.a ? Object.keys(d.a).join() : "-"','Object.keys(d).join()','d.a && d.a.value','d.a && typeof d.a.get','d.a && d.a.writable','Object.keys(Object.getOwnPropertyDescriptor(p, "a")).join()','Object.getOwnPropertyDescriptor(p, "a").enumerable'];
 for(const result of results)for(const keys of ['',' ownKeys() { return ["a"]; },'])for(const observe of observations){
  const text=`var p = new Proxy({a: 1}, {${keys} getOwnPropertyDescriptor(t, k) { ${result} }});\nvar d = Object.getOwnPropertyDescriptors(p);\neval(${observe} + ";");\n`;
  const expected=oracle(text);
  if(expected===null)continue;
  expect({text,admitted:choices(text)}).toEqual({text,admitted:[expected]});
 }
},900_000);

test('a deep forwarding chain reads the innermost target\'s keys',()=>{
 const names=Array.from({length:64},(_,index)=>'k'+index);
 const text=`var p = {${names.map(name=>`${name}: "${name};"`).join(', ')}};\nfor (var i = 0; i < 64; i++) p = new Proxy(p, {});\nvar d = Object.getOwnPropertyDescriptors(p);\neval(d.k63.value + Object.keys(d).length + ";");\n`;
 expect(oracle(text)).toBe('k63;64;');
 expect(choices(text)).toEqual(['k63;64;']);
},900_000);

test('a trap that throws, answers a non-object or an invalid List, throws',()=>{
 for(const answer of ['ownKeys() { return ["k"]; }, getOwnPropertyDescriptor() { throw new Error("x"); }','ownKeys() { return ["k"]; }, getOwnPropertyDescriptor() { return 1; }','ownKeys() { return ["k"]; }, getOwnPropertyDescriptor() { return null; }','ownKeys() { return ["k", "k"]; }','ownKeys() { return [1]; }','ownKeys() { throw new Error("x"); }','ownKeys: 1']){
  const text=`var s = "a;";\nvar p = new Proxy({}, {${answer}});\ntry { Object.getOwnPropertyDescriptors(p); s = "b;"; } catch (e) { s = "c;"; }\neval(s);\n`;
  expect({answer,expected:oracle(text)}).toEqual({answer,expected:'c;'});
  const admitted=choices(text);
  expect({answer,covered:admitted===null||admitted.includes('c;')}).toEqual({answer,covered:true});
 }
},900_000);

test('a key list the analysis cannot see leaves the result open',()=>{
 const text=`var s = "a;";\nvar p = new Proxy({}, {ownKeys() { return JSON.parse('["k"]'); }, getOwnPropertyDescriptor(t, k) { return {value: "b;", configurable: true}; }});\nvar d = Object.getOwnPropertyDescriptors(p);\nfor (var k in d) s = d[k].value;\neval(s);\n`;
 expect(oracle(text)).toBe('b;');
 const admitted=choices(text);
 expect(admitted===null||admitted.includes('b;')).toBe(true);
},900_000);
