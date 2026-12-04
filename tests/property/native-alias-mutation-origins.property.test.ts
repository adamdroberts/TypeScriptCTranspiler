import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A value a native returns may be any object that reached a native, so a
 * write through it (a store, a definition, a deletion, a prototype change,
 * a native's own mutation of its receiver or arguments) may change such an
 * object. What that change stores is a native value or a program value
 * that escaped to a native: it is never unknown code. A later read of the
 * changed object throws only what a native's accessor throws, and a member
 * it reads runs only through the escapes. Programs cross how the object
 * reaches a native, which native value stands for it, how that value is
 * mutated (inside a function) and how the object is then observed; the
 * analysis must admit what node:vm evaluates (with Test262's host, as its
 * harness runs), and a program function nothing calls stays uncalled. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-native-alias-'));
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

const escapes=['new WeakRef(g);','[g].map(function (x) { return x; });','Reflect.ownKeys(g);'];
const natives=['new WeakRef({}).deref()','new WeakRef(g).deref()','Object.groupBy([g], function () { return "a"; }).a[0]','new Map([[1, g]]).get(1)'];
const mutations=['N.toString();','N.k = 1;','Object.defineProperty(N, "k", {value: 1});','delete N.h;','Array.prototype.reverse.call(N);','Object.setPrototypeOf(N, null);','N.__proto__ = {};','Object.assign(N, {h: 2});'];
const observations=['try { var x = g.h; } catch (e) { e.message += ""; }','try { g.h(); } catch (e) { String(e); }','try { var y = g.h + ""; } catch (e) {}','try { for (var k in g) {} } catch (e) { e.message += ""; }'];
const run=(escape:string,native:string,mutation:string,observation:string)=>
 `var r = "0;", f = function () { r = "2;"; }, g = {h: function () {}};\n${escape}\nfunction run() { var N = ${native}; ${mutation} }\nrun();\n${observation}\neval(r);\n`;

test('a write through a native value is admitted with every later observation',async()=>{
 for(const escape of escapes)for(const native of natives)for(const mutation of mutations)for(const observation of observations){
  const source=run(escape,native,mutation,observation),expected=oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected!)}).toEqual({source,expected,admitted:true});
 }
},900_000);

test('a native mutation runs no program code',async()=>{
 for(const escape of escapes)for(const mutation of [0,1,3,4,6,7].map(index=>mutations[index]!))for(const observation of [0,1,3].map(index=>observations[index]!)){
  const source=run(escape,natives[0]!,mutation,observation),admitted=await choices(source);
  expect({source,proven:admitted!==null,ran:!!admitted?.includes('2;')}).toEqual({source,proven:true,ran:false});
 }
},600_000);
