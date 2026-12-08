import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Iterator.from(O) (ES2026 27.1.3.2.1, 7.4.12 GetIteratorFlattenable with
 * iterate-string-primitives): a non-Object O other than a String throws a
 * TypeError before anything is read, so a primitive's @@iterator never
 * runs; otherwise O's @@iterator is read and called (O itself when it is
 * undefined or null), a non-Object iterator throws a TypeError, next is
 * read, and OrdinaryHasInstance(%Iterator%, iterator) selects the iterator
 * itself or a wrapper. Programs cross the argument (primitives, a String,
 * a String object, objects with and without @@iterator, one whose
 * @@iterator returns a primitive or throws, a getter that throws, a Proxy
 * whose getPrototypeOf throws) with a Number.prototype @@iterator that
 * records whether it ran; the analysis must admit what node:vm evaluates.
 * Without a Proxy or unknown iterator, Iterator.from throws only what its
 * steps complete with, never a value unknown code made. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-iterator-from-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 vm.runInContext(source,context);
 return typeof sources[0]==='string'?sources[0]:null;
}

const iterator='{next: function () { return {done: true}; }}';
const argumentsList=[
 '5','true','undefined','null','Symbol()','10n',
 '"ab"','new String("ab")','new Number(5)',
 `{[Symbol.iterator]: function () { return ${iterator}; }}`,
 iterator,
 '{[Symbol.iterator]: function () { return 1; }}',
 '{[Symbol.iterator]: function () { throw E; }}',
 '{get [Symbol.iterator]() { throw E; }}',
 `new Proxy(${iterator}, {getPrototypeOf: function () { throw E; }})`,
];

test('Iterator.from runs its steps as node:vm evaluates them',async()=>{
 for(const argument of argumentsList){
  const source=`var E = new RangeError("e"), ran = "n";\n`+
   `Number.prototype[Symbol.iterator] = function () { ran = "y"; return ${iterator}; };\n`+
   `var kind;\ntry { var w = Iterator.from(${argument}); kind = typeof w.next === "function" ? "i" : "o"; }\n`+
   `catch (e) { kind = e === E ? "E" : e instanceof TypeError ? "T" : "x"; }\neval(kind + ran + ";");\n`;
  const expected=oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,proven:admitted!==null,admitted:!!admitted?.includes(expected!)}).toEqual({source,expected,proven:true,admitted:true});
 }
},900_000);

// An escaped function is reachable from unknown code: calling a member of
// an unknown exception may run it. Iterator.from's own exceptions are
// native TypeErrors, which have no such member.
test('Iterator.from throws nothing but its steps\' completions',async()=>{
 const escaped='var called = "n;";\nfunction g() { called = "y;"; }\nvar h = {g: g};\n';
 for(const argument of ['5','true','undefined','Symbol()','"ab"',`{[Symbol.iterator]: function () { return ${iterator}; }}`,iterator]){
  const source=`${escaped}try { Iterator.from(${argument}); } catch (e) { if (e.g) e.g(); }\neval(called);\n`;
  expect({source,admitted:await choices(source)}).toEqual({source,admitted:['n;']});
 }
},600_000);
