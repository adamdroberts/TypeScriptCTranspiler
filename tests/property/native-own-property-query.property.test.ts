import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* HasOwnProperty and Object.hasOwn call the receiver's [[GetOwnProperty]]
 * (ES2026 20.1.3.2, 20.1.2.13, 7.3.12). On a native value (an object a
 * native made, or a represented one that reached a native) that runs no
 * program code unless the value is a Proxy that escaped to the native, whose
 * getOwnPropertyDescriptor trap then runs as an escaped callable: it may
 * write program state or throw, and a revoked Proxy throws a TypeError.
 * Programs cross how a Proxy (or no Proxy) reaches a native, which native
 * value stands for it, what its trap does, how the query is made (inside a
 * function, with a computed key) and how its result, effect or exception is
 * observed; the analysis must admit what node:vm evaluates. A query on a
 * native value when no program callable escaped runs no program code. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-native-own-query-'));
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

const handlers=[
 'var p = new Proxy({k: 1}, {});',
 'var p = new Proxy({}, {getOwnPropertyDescriptor: function (t, k) { r = "2;"; return undefined; }});',
 'var p = new Proxy({}, {getOwnPropertyDescriptor: function () { throw "1;"; }});',
 'var q = Proxy.revocable({}, {}), p = q.proxy; q.revoke();',
 'var p = {k: 1};',
];
const natives=['new WeakRef(p).deref()','new Map([[1, p]]).get(1)','Reflect.get([p], 0)','[p].map(function (x) { return x; })[0]','Date.prototype.toString'];
const queries=[
 'Object.prototype.hasOwnProperty.call(N, "k")',
 'Object.hasOwn(N, "k")',
 'Object.prototype.hasOwnProperty.call(N, K)',
 'Object.hasOwn(N, K)',
];
const observations=[
 (query:string)=>`function run(N, K) { try { ${query}; } catch (e) {} }`,
 (query:string)=>`function run(N, K) { try { ${query}; } catch (e) { r = typeof e === "string" ? e : (e instanceof TypeError) + ";"; } }`,
 (query:string)=>`function run(N, K) { r = ${query} + ";"; }`,
];
const program=(handler:string,native:string,query:string,observe:(query:string)=>string)=>
 `var r = "0;", k = "k";\n${handler}\n${observe(query)}\nvar holder = {n: ${native}};\ntry { run(holder[k + "n" === "kn" ? "n" : k], k); } catch (e) { r = "u;"; }\neval(r);\n`;

test('an own-property query of a native value is admitted with its trap effects',async()=>{
 for(const handler of handlers)for(const native of natives)for(const query of queries)for(const observe of observations){
  const source=program(handler,native,query,observe),expected=oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected!)}).toEqual({source,expected,admitted:true});
 }
},900_000);

test('an own-property query of a native value runs no program code nothing escaped',async()=>{
 for(const native of ['Date.prototype.toString','new WeakRef({}).deref()','Object.getPrototypeOf(new Map())'])for(const query of queries)for(const observe of observations){
  const source=`var r = "0;", k = "k", f = function () { r = "2;"; };\n${observe(query)}\nvar holder = {n: ${native}};\ntry { run(holder[k + "n" === "kn" ? "n" : k], k); } catch (e) { r = "u;"; }\neval(r);\n`;
  const admitted=await choices(source);
  expect({source,proven:admitted!==null,ran:!!admitted?.includes('2;')}).toEqual({source,proven:true,ran:false});
 }
},600_000);
