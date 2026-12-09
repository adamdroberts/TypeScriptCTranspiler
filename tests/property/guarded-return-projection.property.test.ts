import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A function's result at one call is what that call's own arguments make
 * it return (ES2026 10.2.1.4 OrdinaryCallEvaluateBody): a `return` under an
 * `if` contributes only when that call's condition takes the branch, and
 * `t[k]` reads the property named by that call's ToPropertyKey(k) (13.3.3).
 * Programs call one selector with several keys, before and after the
 * observed call, and reach it directly and as a Proxy `get` trap; the
 * analysis must admit exactly the source node:vm evaluates. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-guarded-return-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}
function oracle(source:string):string[] {
 const sources:string[]=[];
 const context=vm.createContext({Proxy,eval:(text:unknown)=>{if(typeof text==='string')sources.push(text);}});
 vm.runInContext(source,context);
 return [...new Set(sources)].sort();
}

const table='var T = {a: "A;", b: "B;", c: "C;", 1: "N;"};\n';
// Guarded selectors: some keys return a constant, the rest read T.
const selectors=[
 'function sel(t, k) { if (k === "a") return "ga;"; return t[k]; }',
 'function sel(t, k) { if (k !== "b") { if (k === 1) return "g1;"; return t[k]; } return "gb;"; }',
 'function sel(t, k) { if (typeof k === "number") return "num;"; return t[k]; }',
];
const keys=['"a"','"b"','"c"','1'];
test('each call returns what its own arguments select',async()=>{
 for(const selector of selectors)for(const observed of keys)for(const other of keys){
  for(const proxy of [false,true]){
   const call=proxy?(key:string)=>`P[${key}]`:(key:string)=>`sel(T, ${key})`;
   const setup=proxy?'var P = new Proxy(T, {get: function (t, k) { return sel(t, k); }});\n':'';
   const source=`${table}${selector}\n${setup}var before = ${call(other)};\nvar v = ${call(observed)};\nvar after = ${call(other)};\neval(v);\n`;
   expect({source,admitted:await choices(source)}).toEqual({source,admitted:oracle(source)});
  }
 }
},900_000);

// A call whose argument always throws never runs its callee: the guarded
// returns projected for it complete abruptly instead of staying pending.
test('a projected call with an argument that always throws completes abruptly',async()=>{
 for(const guard of ['x === 1','typeof x === "number"','x'])for(const argument of ['v.e[0]','v.e.f','v()']){
  const source=`function one(x) { if (${guard}) return "1"; return "o"; }\nfunction d(v) { return "G" + one(${argument}); }\n`+
   `try { eval(d(1) + ";"); } catch (e) {}\ntry { d({e: [1, 2]}); } catch (e) {}\n`;
  expect({source,admitted:await choices(source)}).toEqual({source,admitted:oracle(source)});
 }
},600_000);

test('a long run of calls keeps each result apart',async()=>{
 const depth=200;
 let body='',calls='';
 for(let index=0;index<depth;index++){body+=`if (k === ${index}) return "r${index};";\n`;calls+=`sel(${index});\n`;}
 const source=`function sel(k) {\n${body}return "none;";\n}\n${calls}var v = sel(${depth-1});\n${calls}eval(v);\n`;
 expect(await choices(source)).toEqual([`r${depth-1};`]);
},600_000);
