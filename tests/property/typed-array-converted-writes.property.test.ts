import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A TypedArray's [[Set]] and [[DefineOwnProperty]] at a canonical numeric
 * key (ES2026 10.4.5.5, 10.4.5.3) store the value through
 * TypedArraySetElement, whose ToNumber or ToBigInt is the only program code
 * the write can run; an Array's "length" converts in ArraySetLength. The
 * write models that conversion itself, so a write whose key the analysis
 * does not know runs no other code. Programs cross targets, keys, values
 * and the ways to write; the analysis must admit what node:vm evaluates
 * (with Test262's host), and a primitive written at any numeric key of a
 * TypedArray runs no program function. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-typed-array-writes-'));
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

const targets=['new Uint8Array(2)','new BigInt64Array(2)','[1, 2]','new (class extends Uint8Array {})(2)','new Float32Array(new ArrayBuffer(8))'];
const keys=['0','"1"','Math.floor(Math.random())','"-0"','"1.5"','"length"','"foo"'];
const values=['1','"2"','1n','{valueOf: f}','{toString: f, valueOf: null}'];
const writes=['t[K] = V;','Reflect.set(t, K, V);','Object.defineProperty(t, K, {value: V, writable: true, enumerable: true, configurable: true});'];
const run=(target:string,key:string,value:string,write:string)=>
 `var r = "0;", f = function () { r = "2;"; return 1; }, t = ${target};\nfunction run() { try { ${write.replace('K',key).replace('V',value)} } catch (e) {} }\nrun();\neval(r);\n`;

test('every write to a TypedArray or Array key is admitted with its conversion',async()=>{
 for(const target of targets)for(const key of keys)for(const value of values)for(const write of writes){
  const source=run(target,key,value,write),expected=oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected!)}).toEqual({source,expected,admitted:true});
 }
},900_000);

test('a primitive written at a numeric key of a TypedArray runs no program code',async()=>{
 for(const target of [targets[0]!,targets[1]!,targets[4]!])for(const key of keys.slice(0,3))for(const value of values.slice(0,3))for(const write of writes){
  const source=run(target,key,value,write),admitted=await choices(source);
  expect({source,proven:admitted!==null,ran:!!admitted?.includes('2;')}).toEqual({source,proven:true,ran:false});
 }
},600_000);
