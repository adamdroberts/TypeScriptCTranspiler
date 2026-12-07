import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Promise.all, allSettled, race and any (ES2026 27.2.4.1-27.2.4.5) with
 * C = %Promise% Get C.resolve and check it is callable, iterate the
 * iterable, resolve each value through C.resolve and Invoke its then with
 * the element functions; every abrupt completion rejects the result. all
 * fulfils with an Array of the values, allSettled with an Array of
 * {status, value|reason} records, race settles as the first settled value
 * and any fulfils with the first value or rejects with an AggregateError
 * whose errors are the reasons. Programs cross the combinator, the iterable
 * (empty, values, settled and rejected Promises, thenables that fulfil with
 * a thenable or reject, a generator, an iterator whose next throws, a
 * non-iterable) and C.resolve (intrinsic, replaced, not callable); the
 * analysis must admit what node:vm evaluates. A combinator runs no code
 * beyond these steps. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-promise-combinators-'));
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

const members=['all','allSettled','race','any'];
const iterables=[
 '[]',
 '[1, 2]',
 '[Promise.resolve(1), Promise.reject(E)]',
 '[{then: function (f) { f({then: function (g) { g(2); }}); }}, 1]',
 '[{then: function (f, r) { r(E); }}]',
 '(function* () { yield 2; yield Promise.reject(E); })()',
 '{[Symbol.iterator]: function () { return {next: function () { throw E; }}; }}',
 '1',
];
const resolves=[
 '',
 'var original = Promise.resolve; Promise.resolve = function (v) { return original.call(this, v === 1 ? 2 : v); };',
 'Promise.resolve = 1;',
];
const describe=`var E = new RangeError("e");
function one(x) {
  if (x === 1) return "1"; if (x === 2) return "2"; if (x === undefined) return "u"; if (x === E) return "E";
  if (x instanceof TypeError) return "T";
  if (typeof x === "object" && x !== null && x.status === "fulfilled") return x.value === 1 ? "F1" : x.value === 2 ? "F2" : "F?";
  if (typeof x === "object" && x !== null && x.status === "rejected") return x.reason === E ? "RE" : "R?";
  return "o";
}
function describe(v) {
  if (Array.isArray(v)) return (v.length === 0 ? "A0" : v.length === 1 ? "A1" : v.length === 2 ? "A2" : "An") + one(v[0]) + one(v[1]);
  if (v instanceof AggregateError) return Array.isArray(v.errors) ? "G" + one(v.errors[0]) : "Gx";
  return one(v);
}
`;
const program=(member:string,iterable:string,resolve:string)=>
 `${describe}function report(text) { eval(text); }\n${resolve}\nvar r;\ntry { r = Promise.${member}(${iterable}); } catch (e) { r = null; report("sync;"); }\n`+
 `if (r) r.then(function (v) { report("f" + describe(v) + ";"); }, function (e) { report("r" + describe(e) + ";"); });\n`;

test('a Promise combinator settles as node:vm evaluates it',async()=>{
 for(const member of members)for(const iterable of iterables)for(const resolve of resolves){
  const source=program(member,iterable,resolve),expected=await oracle(source);
  // Promise.race over an empty iterable never settles: nothing to admit.
  if(expected===null&&member==='race'&&iterable==='[]')continue;
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,proven:admitted!==null,admitted:!!admitted?.includes(expected!)}).toEqual({source,expected,proven:true,admitted:true});
 }
},900_000);

test('a Promise combinator runs no code beyond its steps',async()=>{
 for(const member of members){
  const source=`var called = "n;";\nfunction g() { called = "y;"; }\nvar h = {g: g};\n`+
   `Promise.${member}([1]).then(function () { eval(called); }, function () { eval(called); });\n`;
  expect({source,admitted:await choices(source)}).toEqual({source,admitted:['n;']});
 }
},600_000);
