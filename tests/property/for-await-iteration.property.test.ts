import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* `for await (x of operand)` (ES2026 7.4.3 GetIterator(obj, async), 27.1.6
 * CreateAsyncFromSyncIterator, 14.7.5.7 ForIn/OfBodyEvaluation) calls the
 * operand's @@asyncIterator, or when that is undefined or null iterates its
 * sync iterator and awaits each value (a thenable's then runs); each async
 * next() result is awaited and must be an Object, whose done and value are
 * read; an abrupt body closes the iterator, whose return result is awaited.
 * Every abrupt step rejects the enclosing async function. Programs cross
 * the operand (values, settled and rejected Promises, a thenable, a custom
 * async iterator, one whose next result is not an Object, a non-callable
 * @@asyncIterator, a custom sync iterator with return, a non-iterable) with
 * the loop body (collect, break, throw, destructure); the analysis must
 * admit what node:vm evaluates. A for await runs no code beyond these
 * steps, and a value it awaits is that value. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-for-await-'));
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

const operands=[
 '[1, 2]',
 '[Promise.resolve(1), 2]',
 // A loop that stops first leaves the rejection unawaited: it is handled
 // beforehand so that no rejection is left unhandled in the host.
 '[1, function () { var p = Promise.reject(E); p.catch(function () {}); return p; }()]',
 '[{then: function (f) { f(2); }}]',
 '{[Symbol.asyncIterator]: function () { var n = 0; return {next: function () { n++; return Promise.resolve({done: n > 2, value: n}); }, return: function () { log = "c"; return {}; }}; }}',
 '{[Symbol.asyncIterator]: function () { return {next: function () { return 1; }}; }}',
 '{[Symbol.asyncIterator]: 1}',
 '{[Symbol.asyncIterator]: null, [Symbol.iterator]: function () { var n = 0; return {next: function () { n++; return {done: n > 2, value: n}; }, return: function () { log = "s"; return {}; }}; }}',
 '1',
];
// Each body records what it saw in constant assignments, so that every
// program stays proven (a String grown across iterations is not).
const bodies=[
 'if (v === 1) a = "1"; else if (v === 2) b = "2"; else c = "?";',
 'a = v === 1 ? "1" : "?"; break;',
 'throw F;',
 'var [w] = [v]; if (w === 2) b = "2"; else c = "-";',
];
const one=`function one(x) { if (x === E) return "E"; if (x === F) return "F"; if (x instanceof TypeError) return "T"; return "o"; }\n`;
const program=(operand:string,body:string)=>
 `var E = new RangeError("e"), F = new SyntaxError("f"), a = "", b = "", c = "", log = "";\n${one}function report(text) { eval(text); }\n`+
 `async function run() { for await (var v of ${operand}) { ${body} } }\n`+
 `run().then(function () { report("f" + a + b + c + log + ";"); }, function (e) { report("r" + one(e) + a + b + c + log + ";"); });\n`;

test('a for await loop iterates as node:vm evaluates it',async()=>{
 for(const operand of operands)for(const body of bodies){
  const source=program(operand,body),expected=await oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,proven:admitted!==null,admitted:!!admitted?.includes(expected!)}).toEqual({source,expected,proven:true,admitted:true});
 }
},900_000);

test('a for await loop binds the awaited values and runs no code beyond its steps',async()=>{
 for(const [operand,read] of [['[7]','v'],['[Promise.resolve(7)]','v'],['[{then: function (f) { f(7); }}]','v'],['[[7]]','v[0]']] as const){
  const source=`function report(text) { eval(text); }\nasync function run() { for await (const v of ${operand}) { report(${read} === 7 ? "7;" : "x;"); } }\nrun();\n`;
  expect({source,admitted:await choices(source)}).toEqual({source,admitted:['7;']});
 }
 const source=`var called = "n;";\nfunction g() { called = "y;"; }\nvar h = {g: g};\nasync function run() { for await (const [x] of [[1]]) {} }\n`+
  `run().then(function () { eval(called); });\n`;
 expect({source,admitted:await choices(source)}).toEqual({source,admitted:['n;']});
},600_000);
