import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* `yield* operand` (ES2026 15.5.5) takes the operand's iterator (in an
 * async generator its @@asyncIterator, else its sync iterator through
 * CreateAsyncFromSyncIterator) and forwards what the generator receives:
 * next(v) to the iterator's next, throw(e) to its throw (none: the iterator
 * is closed and a TypeError thrown), return(v) to its return. Each result
 * (awaited for an async iterator) must be an Object; its value is yielded,
 * is the expression's value once done, or the generator's return value
 * after a forwarded return. Programs cross the generator kind, the operand
 * (an Array, a generator with a return value, custom iterators with and
 * without throw and return, an async iterator) and how the generator is
 * driven (next, throw, return); the analysis must admit what node:vm
 * evaluates. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-yield-delegation-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}
// The context shares the host's job queue: a macrotask turn drains it.
async function oracle(source:string):Promise<string|null> {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 try{vm.runInContext(source,context);}catch{}
 await new Promise(resolve=>setTimeout(resolve,0));
 return typeof sources[0]==='string'?sources[0]:null;
}

const iterator=(members:string)=>`{[Symbol.iterator]: function () { var n = 0; return {${members}}; }}`;
const operands=[
 '[1, 2]',
 'function* () { yield 1; return 5; }()',
 iterator('next: function (v) { n++; if (v === 7) a = "7"; return {done: n > 2, value: n}; }, throw: function (e) { b = "t"; return {done: true, value: 6}; }, return: function (v) { c = v === 8 ? "8" : "r"; return {done: true, value: v}; }'),
 iterator('next: function () { n++; return {done: n > 2, value: n}; }, return: function () { c = "c"; return {}; }'),
 iterator('next: function () { return 1; }'),
];
const asyncOperands=[
 '{[Symbol.asyncIterator]: function () { var n = 0; return {next: function (v) { n++; if (v === 7) a = "7"; return Promise.resolve({done: n > 2, value: n}); }, return: function (v) { c = "r"; return Promise.resolve({done: true, value: v}); }}; }}',
 '[Promise.resolve(1), 2]',
];
const one=`function one(x) { if (x === 1) return "1"; if (x === 2) return "2"; if (x === 5) return "5"; if (x === 6) return "6"; if (x === 8) return "8"; if (x === undefined) return "u"; if (x === E) return "E"; if (x instanceof TypeError) return "T"; return "o"; }\n`;
const prelude=`var E = new RangeError("e"), a = "", b = "", c = "", d = "";\n${one}function report(text) { eval(text); }\n`;
const syncDrivers=[
 'try { var s = it.next(); var t = it.next(7); report(one(s.value) + one(t.value) + a + b + c + ";"); } catch (e) { report("x" + one(e) + a + b + c + ";"); }',
 'try { it.next(); var t = it.throw(E); report("n" + one(t.value) + a + b + c + ";"); } catch (e) { report("x" + one(e) + a + b + c + ";"); }',
 // Run to completion: the generator returns what yield* evaluated to.
 'try { it.next(); it.next(); it.next(); var u = it.next(); report("d" + one(u.value) + d + ";"); } catch (e) { report("x" + one(e) + ";"); }',
 'try { it.next(); var t = it.return(8); report("n" + one(t.value) + a + b + c + ";"); } catch (e) { report("x" + one(e) + a + b + c + ";"); }',
];
const asyncDrivers=[
 // The second value and what the iterator saw: an observation of every
 // part would exceed the finite choices the analysis enumerates.
 'it.next().then(function () { return it.next(7).then(function (t) { report(one(t.value) + a + c + ";"); }); }).catch(function (e) { report("x" + one(e) + a + c + ";"); });',
 'it.next().then(function () { return it.return(8); }).then(function (t) { report("n" + one(t.value) + a + b + c + ";"); }, function (e) { report("x" + one(e) + a + b + c + ";"); });',
];

test('yield* forwards to its iterator as node:vm evaluates it',async()=>{
 const programs:string[]=[];
 for(const operand of operands)for(const driver of syncDrivers)
  programs.push(`${prelude}function* g() { var r = yield* ${operand}; d = r === 5 ? "5" : r === 6 ? "6" : r === 8 ? "8" : r === undefined ? "u" : "o"; return r; }\nvar it = g();\n${driver}\n`);
 for(const operand of [...asyncOperands,...operands.slice(0,4)])for(const driver of asyncDrivers)
  programs.push(`${prelude}async function* g() { var r = yield* ${operand}; d = r === 5 ? "5" : r === 6 ? "6" : r === 8 ? "8" : r === undefined ? "u" : "o"; return r; }\nvar it = g();\n${driver}\n`);
 for(const source of programs){
  const expected=await oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,proven:admitted!==null,admitted:!!admitted?.includes(expected!)}).toEqual({source,expected,proven:true,admitted:true});
 }
},900_000);
