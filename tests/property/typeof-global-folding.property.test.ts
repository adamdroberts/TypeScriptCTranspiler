import {expect,test} from 'bun:test';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {compile} from '../../src/compile';

/* `typeof X` of a global name is the type of the global object's property
 * at run time (ES2026 13.5.3; an unresolvable reference gives
 * "undefined"). The compiler may fold it only to the value the runtime's
 * global object gives. ECMA-402's Intl is outside the ES2026 target, so
 * this runtime has no Intl global, and names TypeScript's libraries declare
 * (window, document, WebAssembly) are not ES2026 globals either. Every
 * static form (the value, ===, !==, a conditional, an if, a typeof guard
 * before a member access) must agree with the dynamic
 * `typeof globalThis[name]`, also after the program reassigns or deletes
 * a global. */

const NAMES=['Intl','Temporal','WebAssembly','window','document','Atomics','JSON','Reflect','Math',
 'Error','SuppressedError','Function','Object','Promise','Proxy','RegExp','Iterator','SharedArrayBuffer','Symbol','globalThis','undefined','NaN'];
function program(mutate:boolean):string{
 let text='const out = [];\n';
 if(mutate)text+='globalThis.JSON = 1; delete globalThis.Reflect; var g = globalThis; g.Atomics = "s"; g.Temporal = {};\n';
 for(const name of NAMES){
  text+=`{ const dynamic = typeof globalThis[${JSON.stringify(name)}];\n`;
  text+=`  const forms = [typeof ${name}, typeof ${name} === "undefined" ? "undefined" : "defined", typeof ${name} !== "undefined" ? "defined" : "undefined", (() => { if (typeof ${name} !== "undefined") return "defined"; return "undefined"; })(), typeof ${name} === "object" ? "object" : "other"];\n`;
  text+=`  const expected = [dynamic, dynamic === "undefined" ? "undefined" : "defined", dynamic === "undefined" ? "undefined" : "defined", dynamic === "undefined" ? "undefined" : "defined", dynamic === "object" ? "object" : "other"];\n`;
  text+=`  out.push(${JSON.stringify(name)} + ":" + (forms.join() === expected.join() ? "agree" : forms.join() + "/" + expected.join())); }\n`;
 }
 text+='out.push(typeof Intl !== "undefined" ? String(Intl.Collator) : "no Intl");\n';
 return text+'console.log(out.join("\\n"));\n';
}
async function run(source:string):Promise<string>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-typeof-global-'));
 try{
  const entry=join(root,'main.js');await writeFile(entry,source);
  const diagnostics:string[]=[],output=join(root,'program');
  const built=await compile({entry,output,buildDir:join(root,'build'),diagnosticWriter:x=>diagnostics.push(x)});
  expect({code:built.exitCode,diagnostics}).toEqual({code:0,diagnostics:[]});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:120000});
  expect({code:native.exitCode,stderr:native.stderr.toString()}).toEqual({code:0,stderr:''});
  return native.stdout.toString();
 }finally{await rm(root,{recursive:true,force:true});}
}

test('typeof of a global name folds only to the runtime global object\'s answer',async()=>{
 for(const mutate of [false,true]){
  const lines=(await run(program(mutate))).trim().split('\n');
  expect(lines).toEqual([...NAMES.map(name=>name+':agree'),'no Intl']);
 }
},600_000);
