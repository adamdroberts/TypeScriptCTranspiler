import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Date, DataView, ArrayBuffer, SharedArrayBuffer, WeakMap, WeakSet, WeakRef
 * and FinalizationRegistry own a `prototype` (ES2026 21.4.3.3, 25.3.3.1,
 * 25.1.5.2, 25.2.4.2, 24.3.2.1, 24.4.2.1, 26.1.2.1, 26.2.2.1): an ordinary
 * object inheriting %Object.prototype% whose methods and accessors are
 * built-in functions. Their instances inherit it. A member read gives a
 * native value (or what the program stored there); a call runs program code
 * only through the arguments it converts or calls; an accessor throws a
 * TypeError for a receiver without the internal slots. Programs cross the
 * builtins with member observations; the analysis must admit what node:vm
 * evaluates (with Test262's host, as its harness runs), and calling a member with primitive arguments must not stand
 * for unknown code (a program function nothing calls stays uncalled). */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-native-prototype-'));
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

const builtins:readonly [string,string,string][]=[
 ['Date','new Date(0)','getTime'],['DataView','new DataView(new ArrayBuffer(4))','getInt8'],['ArrayBuffer','new ArrayBuffer(4)','slice'],
 ['SharedArrayBuffer','new SharedArrayBuffer(4)','slice'],['WeakMap','new WeakMap()','has'],['WeakSet','new WeakSet()','has'],
 ['WeakRef','new WeakRef({})','deref'],['FinalizationRegistry','new FinalizationRegistry(function () {})','unregister'],
];
const observations=(name:string,method:string):string[]=>[
 `typeof ${name}.prototype`,`typeof o.${method}`,`typeof o.missingMember`,`String(o.constructor === ${name})`,
 `String(Object.getPrototypeOf(o) === ${name}.prototype)`,`typeof o.${method}(0)`,`Object.prototype.toString.call(o)`,
 `typeof ${name}.prototype.byteLength`,`typeof Object.create(${name}.prototype).byteLength`,`typeof Object.create(${name}.prototype).buffer`,
 `typeof o.${method}({valueOf: f, toString: f})`,`(${name}.prototype.${method} = f, typeof o.${method}())`,
 `(${name}.prototype.extra = f, typeof o.extra())`,`String(o.hasOwnProperty("${method}"))`,`String("${method}" in o)`,
 `typeof (o + "")`,`String(o instanceof ${name})`,`typeof Reflect.get(${name}.prototype, "${method}")`,
];

test('every observation of a native prototype member is admitted',async()=>{
 let observed=0,total=0;
 for(const [name,construction,method] of builtins)for(const observation of observations(name,method)){
  total++;
  const source=`var r = "0;", f = function () { r = "2;"; return 1; }, o = ${construction};\ntry { r = ${observation} + ";" + (r === "2;" ? "2" : ""); } catch (e) { r = (e instanceof TypeError ? "t" : "o") + ";" + (r === "2;" ? "2" : ""); }\neval(r);\n`;
  const expected=oracle(source);if(expected===null)continue;observed++;
  const admitted=await choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected)}).toEqual({source,expected,admitted:true});
 }
 expect(observed).toBe(total);
},900_000);

test('a native prototype member runs no program code',async()=>{
 for(const [name,construction,method] of builtins)for(const call of [`o.${method}(0)`,`o.${method}()`,`${name}.prototype.${method}.call(o, 1)`,`o.missingMember`,`o.byteLength`]){
  const source=`var r = "0;", f = function () { r = "2;"; }, o = ${construction};\ntry { var x = ${call}; } catch (e) { r = "1;"; }\neval(r);\n`;
  const admitted=await choices(source);
  expect({source,proven:admitted!==null,ran:!!admitted?.includes('2;')}).toEqual({source,proven:true,ran:false});
 }
},600_000);
