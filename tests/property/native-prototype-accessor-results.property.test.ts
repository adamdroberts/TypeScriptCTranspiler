import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* The accessors of %ArrayBuffer.prototype%, %SharedArrayBuffer.prototype%
 * and %DataView.prototype% check their receiver's internal slots and throw
 * a TypeError without them; otherwise byteLength, maxByteLength and
 * byteOffset return a Number and resizable, growable and detached a
 * Boolean (ES2026 25.1.6, 25.2.5, 25.3.4), while DataView's buffer is the
 * viewed ArrayBuffer. Programs cross the receiver (fixed-length, resizable,
 * detached and growable buffers, a view, an object that only inherits a
 * prototype) with each accessor read through it and with a redefinition of
 * the accessor by the program; the analysis must admit what node:vm
 * evaluates. A read that completes gives exactly the accessor's type. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-native-accessor-results-'));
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

const receivers=[
 'new ArrayBuffer(8)',
 'new ArrayBuffer(8, {maxByteLength: 16})',
 'function () { var b = new ArrayBuffer(8); b.transfer(); return b; }()',
 'new SharedArrayBuffer(8)',
 'new SharedArrayBuffer(8, {maxByteLength: 16})',
 'new DataView(new ArrayBuffer(8), 2)',
 'Object.create(ArrayBuffer.prototype)',
 'Object.create(DataView.prototype)',
];
const accessors=['byteLength','maxByteLength','resizable','growable','detached','byteOffset','buffer'];
const redefinitions=['','Object.defineProperty(ArrayBuffer.prototype, "byteLength", {get: function () { return "s"; }});'];
const program=(receiver:string,accessor:string,redefinition:string)=>
 `var r = "0;";\n${redefinition}\nvar x = (${receiver});\n`+
 `try { r = typeof x.${accessor} + ";"; } catch (e) { r = (e instanceof TypeError) + ";"; }\neval(r);\n`;

test('a native prototype accessor read gives its type or throws a TypeError',async()=>{
 for(const receiver of receivers)for(const accessor of accessors)for(const redefinition of redefinitions){
  const source=program(receiver,accessor,redefinition),expected=oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,proven:admitted!==null,admitted:!!admitted?.includes(expected!)}).toEqual({source,expected,proven:true,admitted:true});
 }
},900_000);

test('a native prototype accessor read that completes gives exactly its type',async()=>{
 const typed:readonly [string,string,string][]=[
  ['new ArrayBuffer(8)','byteLength','number'],['new ArrayBuffer(8, {maxByteLength: 16})','maxByteLength','number'],
  ['new ArrayBuffer(8)','resizable','boolean'],['new ArrayBuffer(8)','detached','boolean'],
  ['new SharedArrayBuffer(8)','byteLength','number'],['new SharedArrayBuffer(8)','maxByteLength','number'],['new SharedArrayBuffer(8)','growable','boolean'],
  ['new DataView(new ArrayBuffer(8), 2)','byteLength','number'],['new DataView(new ArrayBuffer(8), 2)','byteOffset','number'],
 ];
 for(const [receiver,accessor,type] of typed){
  const source=`var r = "0;";\nvar x = ${receiver};\nr = typeof x.${accessor} + ";";\neval(r);\n`;
  const admitted=await choices(source);
  expect({source,admitted}).toEqual({source,admitted:[type+';']});
 }
},600_000);
