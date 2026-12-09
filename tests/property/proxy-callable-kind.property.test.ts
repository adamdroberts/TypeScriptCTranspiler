import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* ProxyCreate gives a Proxy [[Call]] exactly when its target is callable
 * (ES2026 10.5.15 steps 6-7), and `typeof` (13.5.3) is "function" exactly
 * for an Object with [[Call]]. Programs wrap each kind of target, directly,
 * through another Proxy and through Proxy.revocable, and a guard on the
 * result's type must select the branch node:vm takes. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-proxy-callable-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}
function oracle(source:string):string[] {
 const sources:string[]=[];
 const capture=(text:unknown)=>{if(typeof text==='string')sources.push(text);};
 const context=vm.createContext({Proxy,capture});
 vm.runInContext(source.replaceAll('eval(','capture('),context);
 return [...new Set(sources)].sort();
}

const targets=['{}','[]','function () {}','() => 0','class {}','(function () {}).bind(null)','eval','Proxy','new Proxy({}, {})','new Proxy(function () {}, {})'];
const wrappers=[(t:string)=>`new Proxy(${t}, {})`,(t:string)=>`new Proxy(new Proxy(${t}, {}), {})`,(t:string)=>`Proxy.revocable(${t}, {}).proxy`];
test('a Proxy is a function exactly when its target is callable',async()=>{
 for(const target of targets)for(const wrap of wrappers){
  // A function only reached after the guard proves the branch exact.
  const source=`function kind(p) { if (typeof p !== "function") return "o;"; return "f;"; }\nvar p = ${wrap(target)};\neval(kind(p) + typeof p + ";");\n`;
  expect({source,admitted:await choices(source)}).toEqual({source,admitted:oracle(source)});
 }
},600_000);

test('a deep chain of Proxies keeps its target\'s callability',async()=>{
 const depth=200;
 for(const target of ['{}','function () {}']){
  let value=target;
  for(let index=0;index<depth;index++)value=`new Proxy(${value}, {})`;
  const source=`var p = ${value};\neval(typeof p + ";");\n`;
  expect(await choices(source)).toEqual(oracle(source));
 }
},600_000);
