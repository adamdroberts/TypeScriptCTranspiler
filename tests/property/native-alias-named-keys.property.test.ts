import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A store through a native value (an object a native made, or a
 * represented one that reached a native) may set the written key on any
 * object a native holds (ES2026 10.1.9 [[Set]]): a later read of that key
 * from the represented object, by name, by a computed key or by an
 * unknown index, sees the stored value. Programs cross the represented
 * object (an Array literal, the fresh Arrays concat, slice, map and
 * Array.from return, whose elements are stored under any index, and an
 * object literal), the native that holds it, the key stored through the
 * native value (an index, a name, a computed one) and how the program
 * reads it back; the analysis must admit what node:vm evaluates.
 * Observations compare the value read rather than convert it, so that each
 * program stays proven. A store of a named key reaches only that key: the
 * other elements of a fresh Array keep their values. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-native-alias-keys-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 try{vm.runInContext(source,context);}catch{}
 return typeof sources[0]==='string'?sources[0]:null;
}

const objects=[
 'var p = [f, f];',
 'var p = [f, f].concat([]);',
 'var p = [f, f].slice();',
 'var p = [f, f].map(function (x) { return x; });',
 'var p = Array.from([f, f]);',
 'var p = {0: f, 1: f, k: f};',
];
const natives=['new WeakRef(p).deref()','[p].flat()[0]','Object.fromEntries([["a", p]]).a'];
const stores=['N[0] = "w";','N.k = "w";','N[K] = "w";','N.message = "w";'];
const reads=['p[0]','p[1]','p.k','p[K]','p[i]'];
const program=(object:string,native:string,store:string,read:string)=>
 `var r = "0;", K = "k" + "".length === "k0" ? "1" : "k", f = function () { return "f"; };\n${object}\n`+
 `var holder = {n: ${native}};\nfunction run(N) { ${store} }\nrun(holder[K === "1" ? "n" : "m"]);\n`+
 `var i = K === "1" ? 0 : 1, v = ${read};\nr = v === "w" ? "w;" : v === f ? "f;" : "n;";\neval(r);\n`;

test('a store through a native value is read back from the objects a native holds',async()=>{
 for(const object of objects)for(const native of natives)for(const store of stores)for(const read of reads){
  const source=program(object,native,store,read),expected=oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,proven:admitted!==null,admitted:!!admitted?.includes(expected!)}).toEqual({source,expected,proven:true,admitted:true});
 }
},900_000);

test('a named store through a native value leaves a fresh Array\'s elements',async()=>{
 for(const object of objects.slice(1,5))for(const key of ['message','k','length']){
  // A fresh Array's index 0 is f or, for all the analysis knows of its
  // length, absent.
  const source=`var r = "0;", f = function () { return "f"; };\n${object}\nvar e = new WeakRef({}).deref();\ne.${key} = "w";\nvar v = p[0];\nr = typeof v + ";";\neval(r);\n`;
  const admitted=await choices(source);
  expect({source,admitted:admitted&&[...admitted].sort()}).toEqual({source,admitted:['function;','undefined;']});
 }
},600_000);
