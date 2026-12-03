import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A native's Get on an argument finds the members a program wrote anywhere
 * on its prototype chain (ES2026 10.1.8.1 OrdinaryGet): an intrinsic
 * receiver (Math, Array.prototype) inherits Object.prototype's. Its
 * conversions (7.1.1 ToPrimitive), GetMethod(@@iterator) and
 * LengthOfArrayLike (7.3.18) run those methods and getters. A setter runs
 * only on [[Set]], which no read-only native performs, and an accessor
 * definition stores no value under its key. Programs cross written members,
 * receivers and natives; the analysis must admit what node:vm evaluates,
 * and a setter alone leaves a read-only native's choices exact. */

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
const run=(written:string,call:string):string=>`${written}\nvar r = "0;";\ntry { ${call}; } catch (e) { r = e; }\neval(r);\n`;

const throwing='function () { throw "1;"; }';
const writes=[
 `Object.prototype.valueOf = ${throwing};`,
 `Object.prototype.toString = ${throwing};`,
 `Object.prototype[Symbol.iterator] = ${throwing};`,
 `Object.defineProperty(Object.prototype, "valueOf", {get: ${throwing}});`,
 `Object.defineProperty(Object.prototype, Symbol.iterator, {get: ${throwing}});`,
 `Object.defineProperty(Object.prototype, "length", {get: ${throwing}});`,
 `Array.prototype.valueOf = ${throwing};`,
 `Object.defineProperty(Object.prototype, "toString", {get: ${throwing}, set: function () {}});`,
];
const receivers=['Array.prototype','Math','JSON','Function.prototype','{}','[1]'];
const natives=['new ArrayBuffer(@)','String(@)','Number(@)','Array.from(@)','new Uint8Array(@)','JSON.stringify(@)'];
const call=(native:string,receiver:string)=>native.replace('@',()=>receiver);

test('inherited program members of an escaping argument are reached',()=>{
 let observed=0;
 for(const written of writes)for(const receiver of receivers)for(const native of natives){
  const source=run(written,call(native,receiver)),expected=oracle(source);
  if(expected===null)continue;observed++;
  const admitted=choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected)}).toEqual({source,expected,admitted:true});
 }
 expect(observed).toBe(writes.length*receivers.length*natives.length);
},900_000);

test('a setter alone is never run by a read-only native',()=>{
 for(const key of ['"k"','"valueOf"','Symbol.iterator'])for(const receiver of ['Array.prototype','[1]','Math','JSON'])
  for(const native of ['String(@)','Number(@)','new ArrayBuffer(@)','JSON.stringify(@)','Object.getOwnPropertyDescriptor(@, "k")']){
   const source=run(`Object.defineProperty(Object.prototype, ${key}, {set: ${throwing}});`,call(native,receiver));
   expect({source,expected:oracle(source)}).toEqual({source,expected:'0;'});
   expect({source,choices:choices(source)}).toEqual({source,choices:['0;']});
  }
},900_000);
