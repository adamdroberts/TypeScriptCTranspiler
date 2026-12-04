import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Object.defineProperty with an accessor descriptor calls the target's
 * [[DefineOwnProperty]] (ES2026 20.1.2.4, 10.1.6). On a native value (an
 * object a native made, or a represented one that reached a native) that
 * runs no program code unless the value is a Proxy that escaped to the
 * native, whose defineProperty trap then runs as an escaped callable; a
 * revoked Proxy throws a TypeError. The getter and setter it installs are
 * then reached by natives and by the program through every object the
 * native value may stand for. Programs cross how a Proxy (or no Proxy)
 * reaches a native, which native value stands for it, the accessor defined
 * (with a known or computed key), and how the key is then read or written,
 * through the native value or the represented object; the analysis must
 * admit what node:vm evaluates. Observations compare the value read rather
 * than convert it, so that each program stays proven. An accessor
 * definition on a native value when no program callable escaped runs no
 * program code. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-native-accessor-'));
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
 'var p = new Proxy({}, {});',
 'var p = new Proxy({}, {defineProperty: function (t, k, d) { r = "2;"; return Reflect.defineProperty(t, k, d); }});',
 'var p = new Proxy({}, {defineProperty: function () { throw "1;"; }});',
 'var q = Proxy.revocable({}, {}), p = q.proxy; q.revoke();',
 'var p = {};',
];
const natives=['new WeakRef(p).deref()','new Map([[1, p]]).get(1)','Reflect.get([p], 0)','[p].map(function (x) { return x; })[0]','Date.prototype.toString'];
const definitions=[
 'Object.defineProperty(N, K, {get: function () { r = "3;"; return "g"; }, set: function (v) { v(); }, configurable: true});',
 'Object.defineProperty(N, "k", {get: function () { throw "5;"; }, configurable: true});',
 'Object.defineProperty(N, K, {get: function () { return "g"; }, configurable: true}); r = r + (N[K] === "g" ? "g;" : "n;");',
];
const observations=[
 '',
 'var v = p.k; r = r + (v === "g" ? "g;" : "n;");',
 'p.k = function () { r = "4;"; };',
];
// The definition's exception is recorded, or ignored so that only the
// later read or write can observe what the installed accessors throw.
const recorders=['r = typeof e === "string" ? e : (e instanceof TypeError) + ";";',''];
const program=(handler:string,native:string,definition:string,observe:string,record:string)=>
 `var r = "0;", k = "k";\n${handler}\nfunction run(N, K) { ${definition} }\nvar holder = {n: ${native}};\n`+
 `try { run(holder[k + "n" === "kn" ? "n" : k], k); } catch (e) { ${record} }\n`+
 `try { ${observe} } catch (e) { r = typeof e === "string" ? e : "t;"; }\neval(r);\n`;

test('an accessor definition on a native value is admitted with its trap and accessor effects',async()=>{
 for(const handler of handlers)for(const native of natives)for(const definition of definitions)for(const observe of observations)for(const record of recorders){
  const source=program(handler,native,definition,observe,record),expected=oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=await choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected!)}).toEqual({source,expected,admitted:true});
 }
},900_000);

test('an accessor definition on a native value runs no program code when nothing escaped',async()=>{
 for(const native of ['Date.prototype.toString','new WeakRef({}).deref()','Object.getPrototypeOf(new Map())'])for(const key of ['"k"','K']){
  const source=`var r = "0;", k = "k", f = function () { r = "2;"; };\nfunction run(N, K) { Object.defineProperty(N, ${key}, {get: function () { return 1; }, configurable: true}); }\nvar holder = {n: ${native}};\ntry { run(holder[k + "n" === "kn" ? "n" : k], k); } catch (e) { r = "u;"; }\neval(r);\n`;
  const admitted=await choices(source);
  expect({source,proven:admitted!==null,ran:!!admitted?.includes('2;')}).toEqual({source,proven:true,ran:false});
 }
},600_000);
