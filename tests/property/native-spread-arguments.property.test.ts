import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {nodeReferenceSync} from './node-reference';

/* A native called with a spread whose length the analysis does not know
 * still receives a List: ArgumentListEvaluation (ES2026 13.3.8.1) iterates
 * the spread, and the native reads its operands from the List's positions
 * (an absent one is undefined, ES2026 10.3). The analysis gives each
 * position's values, or every value of the List for a variadic native, so
 * such a call runs only the conversions and mutations its operands allow.
 *
 * Object.defineProperty, Object.defineProperties, Reflect.defineProperty,
 * Reflect.set and Reflect.deleteProperty (20.1.2.3, 20.1.2.4, 28.1.3,
 * 28.1.13, 28.1.4) mutate only their first operand and throw a TypeError
 * for a non-Object one; Reflect.set's receiver is the target when absent.
 * Object.defineProperties reads every own key's descriptor from its
 * Properties object, keys the analysis does not name included.
 * The Math members (21.3.2), Atomics members (25.4), BigInt (21.2.1.1),
 * Symbol (20.4.1.1) and Symbol.for (20.4.2.2) convert their operands and
 * write nothing. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
/** What eval receives in each program, run by the Node reference. */
function evaluated(sources:readonly string[]):string[][] {
 const script='const fs=require("node:fs");const sources=JSON.parse(fs.readFileSync(0,"utf8"));fs.writeSync(1,JSON.stringify(sources.map(source=>{const seen=[];new Function("eval",source)(value=>{seen.push(value);});return seen;})));';
 const reference=nodeReferenceSync(['node','-e',script],{stdin:new TextEncoder().encode(JSON.stringify(sources)),stdout:'pipe',stderr:'pipe',timeout:120_000});
 expect({exitCode:reference.exitCode,stderr:reference.stderr.toString()}).toEqual({exitCode:0,stderr:''});
 return JSON.parse(reference.stdout.toString());
}
/** Each eval call site receives one value in Node; the analysis proposes
 * exactly that value at each site. */
function exact(sources:readonly string[]):void {
 const actual=evaluated(sources);
 const results=sources.map(source=>({source,choices:proposed(source)}));
 expect(results).toEqual(sources.map((source,index)=>({source,choices:actual[index]!.map(value=>[value])})));
}
/** Soundness: each proposal covers what Node evaluates (an unknown
 * proposal covers every value). */
function covering(sources:readonly string[]):void {
 const actual=evaluated(sources);
 const results=sources.map((source,index)=>{const choices=proposed(source);
  return {source,covered:actual[index]!.every((value,site)=>choices[site]===null||!!choices[site]?.includes(value))};});
 expect(results).toEqual(sources.map(source=>({source,covered:true})));
}

// Argument Lists whose length the analysis does not know: an Array grown by
// push, and one of two Arrays.
const SPREADS:readonly ((first:string,rest:string)=>string)[]=[
 (first,rest)=>`const list = [${first}]; list.push(${rest});`,
 (first,rest)=>`const list = Math.random() < 2 ? [${first}, ${rest}] : [${first}, ${rest}, undefined];`,
];

// Each mutation, as the operands after the target and what the target's
// "s" holds afterwards.
const MUTATIONS:readonly {call:string;operands:string;after:string}[]=[
 {call:'Reflect.set',operands:'"s", "b;"',after:'b;'},
 {call:'Reflect.set',operands:'"s", "b;", target',after:'b;'},
 {call:'Reflect.set',operands:'"s"',after:'u;'},
 {call:'Object.defineProperty',operands:'"s", {value: "b;"}',after:'b;'},
 {call:'Reflect.defineProperty',operands:'"s", {value: "b;"}',after:'b;'},
 {call:'Object.defineProperties',operands:'{s: {value: "b;"}}',after:'b;'},
 {call:'Reflect.deleteProperty',operands:'"s"',after:'d;'},
];
function mutation(entry:typeof MUTATIONS[number],spread:typeof SPREADS[number],evaluatedTarget:boolean):string {
 return [
  'var s = "a;";',
  'const target = {s: "a;"}, other = {s: "o;"};',
  spread('target',entry.operands),
  `try { ${entry.call}(...list); } catch {}`,
  evaluatedTarget?'eval(target.s === undefined ? ("s" in target ? "u;" : "d;") : target.s);':'eval(s); eval(other.s);',
 ].join('\n');
}

test('a spread mutation leaves every object but its target unwritten',()=>{
 exact(MUTATIONS.flatMap(entry=>SPREADS.map(spread=>mutation(entry,spread,false))));
});

test('a spread mutation writes its target',()=>{
 covering(MUTATIONS.flatMap(entry=>SPREADS.map(spread=>mutation(entry,spread,true))));
});

// ObjectDefineProperties (20.1.2.3.1) reads each own key's descriptor with
// Get(Props, key), a key the analysis does not name included, and defines
// it on the target only.
test('a Properties object with a key the analysis does not name defines only on the target',()=>{
 exact([
  'var s = "a;"; const target = {s: "a;"}, other = {s: "o;"}; const n = Math.random(); try { target[n] = n; Object.defineProperties(target, target); } catch {} eval(s); eval(other.s);',
  'var s = "a;"; const target = {s: "a;"}, other = {s: "o;"}; const n = Math.random(); try { target[n] = target; Object.defineProperties(other, target); } catch {} eval(s); eval(other.s);',
 ]);
 covering([
  'const other = {s: "o;"}; const p = {}; p[String(Math.random())] = {value: "b;", enumerable: true}; Object.defineProperties(other, p); for (const k in other) if (k !== "s") eval(other[k]);',
  'const other = {s: "o;"}; const p = {}; p[Symbol("q")] = {get() { return "g;"; }}; Object.defineProperties(other, p); for (const k of Object.getOwnPropertySymbols(other)) eval(other[k]);',
 ]);
});

// Natives that only convert their operands, with the List's first value.
const CONVERSIONS:readonly {call:string;first:string}[]=[
 {call:'Math.max',first:'1'},{call:'Math.abs',first:'1'},{call:'Math.atan2',first:'1'},{call:'Math.hypot',first:'1'},
 {call:'Math.sumPrecise',first:'[1]'},{call:'Number',first:'1'},{call:'BigInt',first:'1'},
 {call:'Symbol',first:'"d"'},{call:'Symbol.for',first:'"k"'},{call:'Atomics.add',first:'new Int32Array(4)'},
];
const CONVERTED='{valueOf() { s = "b;"; return 1; }, toString() { s = "b;"; return "1"; }}';

test('a native that converts a spread List runs only its operands\' conversions',()=>{
 exact(CONVERSIONS.flatMap(({call,first})=>SPREADS.map(spread=>
  ['var s = "a;";',spread(first,'0, 1'),`try { ${call}(...list); } catch {}`,'eval(s);'].join('\n'))));
 covering(CONVERSIONS.flatMap(({call,first})=>[
  ...SPREADS.map(spread=>['var s = "a;";',spread(CONVERTED,'0, 1'),`try { ${call}(...list); } catch {}`,'eval(s);'].join('\n')),
  ...SPREADS.map(spread=>['var s = "a;";',spread(first,`0, ${CONVERTED}`),`try { ${call}(...list); } catch {}`,'eval(s);'].join('\n')),
 ]));
});

test('a List grown by a loop and forwarded through rest parameters stays exact',()=>{
 const forward=(depth:number)=>Array.from({length:depth},(_,index)=>`function f${index}(...rest) { return ${index+1<depth?`f${index+1}`:'call'}(...rest); }`).join('\n');
 const calls=[...CONVERSIONS.map(({call})=>call),...MUTATIONS.map(({call})=>call)];
 const source=[
  'var s = "a;";',
  'const target = {s: "a;"}, other = {s: "o;"};',
  'const list = [target];',
  'for (let index = 0; index < 1000; index++) list.push(index % 2 ? "s" : index);',
  `function call(...rest) { for (const native of [${calls.join(', ')}]) try { native(...rest); } catch {} }`,
  forward(64),
  'f0(...list);',
  'eval(s); eval(other.s);',
 ].join('\n');
 const started=performance.now();
 exact([source]);
 expect(performance.now()-started).toBeLessThan(20_000);
});
