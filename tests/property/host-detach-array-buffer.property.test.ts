import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Test262's $262.detachArrayBuffer is the host's DetachArrayBuffer (ES2026
 * 25.1.3.5): it returns undefined, throws a TypeError for an argument that is
 * not an ArrayBuffer (a SharedArrayBuffer, a view, a primitive), and runs no
 * program code. A detached buffer's views then have length 0 and read every
 * element as undefined, and iterating or joining them throws a TypeError.
 * Programs cross arguments and observations; the analysis must admit what
 * node:vm evaluates, and the call must not stand for unknown code: a program
 * function that nothing calls stays uncalled. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-host-detach-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);},__detach:(buffer:ArrayBuffer)=>{structuredClone(buffer,{transfer:[buffer]});}});
 vm.runInContext('var $262 = {detachArrayBuffer: function detachArrayBuffer(buffer) { if (!(buffer instanceof ArrayBuffer)) throw new TypeError("not an ArrayBuffer"); __detach(buffer); }};',context);
 try{vm.runInContext(source,context);}catch{}
 return typeof sources[0]==='string'?sources[0]:null;
}

const buffers=['new ArrayBuffer(4)','new ArrayBuffer(4, {maxByteLength: 8})','new SharedArrayBuffer(4)','new Uint8Array(4)','4','undefined'];
const observations=['typeof t[0]','t.length + ""','b.byteLength + ""','b.detached + ""','t.join()','[...t].join()','typeof $262.detachArrayBuffer'];

test('detaching is admitted with every later observation',async()=>{
 let observed=0;
 for(const buffer of buffers)for(const observation of observations){
  const source=`var b = ${buffer}, t = b instanceof ArrayBuffer ? new Uint8Array(b) : new Uint8Array(2), r = "0;";\ntry { $262.detachArrayBuffer(b); r = ${observation} + ";"; } catch (e) { r = (e instanceof TypeError ? "t" : "o") + ";"; }\neval(r);\n`;
  const expected=oracle(source);if(expected===null)continue;observed++;
  const admitted=await choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected)}).toEqual({source,expected,admitted:true});
 }
 expect(observed).toBe(buffers.length*observations.length);
},600_000);

test('detaching runs no program code',async()=>{
 for(const buffer of buffers){
  const source=`var r = "0;", f = function () { r = "2;"; };\nvar b = ${buffer}, o = {valueOf: f, toString: f};\ntry { $262.detachArrayBuffer(b); } catch (e) { r = "1;"; }\neval(r);\n`;
  const admitted=await choices(source);
  expect({source,proven:admitted!==null,ran:!!admitted?.includes('2;')}).toEqual({source,proven:true,ran:false});
 }
},300_000);
