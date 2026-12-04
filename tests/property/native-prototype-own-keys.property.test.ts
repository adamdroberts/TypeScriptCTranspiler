import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {compile} from '../../src/compile';
import {NATIVE_PROTOTYPE_METHODS,sourceEvaluationInvocations} from '../../src/source-value-flow';
import {runtimeNativePrototypeAccessors} from '../../src/global-bindings';

/* The prototypes of Date, DataView, ArrayBuffer, SharedArrayBuffer, WeakMap,
 * WeakSet, WeakRef and FinalizationRegistry own exactly `constructor`, the
 * methods and accessors their clauses list and one well-known-symbol member
 * (ES2026 21.4.4, 25.3.4, 25.1.6, 25.2.5, 24.3.3, 24.4.3, 26.1.3, 26.2.3).
 * The analysis represents those members, so a key one owns is not also
 * inherited from %Object.prototype% (Date.prototype.toString) and a key it
 * does not own is only inherited (WeakMap.prototype.toString). The compiled
 * runtime must own exactly the table's members; programs cross the
 * prototypes, owned, inherited, accessor, symbol and absent keys and the ways
 * to observe them; the analysis must admit what node:vm evaluates. */

const prototypes=[...NATIVE_PROTOTYPE_METHODS.keys()];

test('the runtime installs exactly the represented own members',async()=>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-native-prototype-keys-'));
 try{
  const entry=join(root,'main.js'),output=join(root,'main');
  await writeFile(entry,`var names = ${JSON.stringify(prototypes)};
for (var i = 0; i < names.length; i++) {
  var p = globalThis[names[i]].prototype, keys = Reflect.ownKeys(p), out = [];
  for (var j = 0; j < keys.length; j++) {
    var k = keys[j], d = Object.getOwnPropertyDescriptor(p, k);
    out.push((typeof k === "symbol" ? "@" + k.description : k) + ":" + ("get" in d ? "accessor" : d.writable ? "data" : "readonly") + (d.enumerable ? ":enumerable" : "") + (d.configurable ? "" : ":fixed"));
  }
  console.log(names[i] + " " + out.sort().join(","));
}
`);
  const diagnostics:string[]=[];
  const built=await compile({entry,output,buildDir:join(root,'build'),diagnosticWriter:x=>diagnostics.push(x)});
  expect({code:built.exitCode,diagnostics}).toEqual({code:0,diagnostics:[]});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:120000});
  const expected=prototypes.map(name=>{
   const members=NATIVE_PROTOTYPE_METHODS.get(name)!;
   return name+' '+['constructor:data',...members.methods.map(key=>key+':data'),...[...runtimeNativePrototypeAccessors.get(name)??[]].map(key=>key+':accessor'),`@Symbol.${members.symbol}:readonly`].sort().join(',');
  }).join('\n')+'\n';
  expect({code:native.exitCode,stderr:native.stderr.toString(),stdout:native.stdout.toString()}).toEqual({code:0,stderr:'',stdout:expected});
 }finally{await rm(root,{recursive:true,force:true});}
},600_000);

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source))[0]?.choices??null;
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 try{vm.runInContext(source,context);}catch{}
 return typeof sources[0]==='string'?sources[0]:null;
}

const keys=['"toString"','"valueOf"','"hasOwnProperty"','"getTime"','"get"','"deref"','"slice"','"getInt8"','"byteLength"','"buffer"','Symbol.toStringTag','Symbol.toPrimitive','"absent"'];
const observations=[
 'r = typeof P[K] + ";";',
 'r = (P[K] === Object.prototype[K]) + ";";',
 'r = Object.prototype.hasOwnProperty.call(P, K) + ";";',
 'var d = Object.getOwnPropertyDescriptor(P, K); r = (d ? typeof d.get + typeof d.set + typeof d.value + d.writable : "none") + ";";',
 'delete P[K]; r = (P[K] === Object.prototype[K]) + ";";',
 'Object.prototype[K] = f; P[K]();',
 'Object.prototype[K] = f; r = (P[K] === f) + ";";',
];
const run=(name:string,key:string,observation:string)=>
 `var r = "0;", f = function () { r = "2;"; }, P = ${name}.prototype, K = ${key};\ntry { ${observation} } catch (e) { if (r === "0;") r = "e;"; }\neval(r);\n`;

test('every read, query and deletion of a native prototype member is admitted',()=>{
 for(const name of prototypes)for(const key of keys)for(const observation of observations){
  const source=run(name,key,observation),expected=oracle(source);
  expect({source,expected:expected!==null}).toEqual({source,expected:true});
  const admitted=choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected!)}).toEqual({source,expected,admitted:true});
 }
},600_000);

test('own members are exactly the table, and other keys are not own',()=>{
 const exact=(source:string,expected:readonly string[])=>expect({source,admitted:choices(source)}).toEqual({source,admitted:expected});
 const hasOwn=(name:string,key:string)=>`var r = "0;";\nr = Object.hasOwn(${name}.prototype, ${key}) + ";";\neval(r);\n`;
 for(const name of prototypes){
  const members=NATIVE_PROTOTYPE_METHODS.get(name)!;
  for(const key of ['"constructor"',...members.methods.map(key=>JSON.stringify(key)),...[...runtimeNativePrototypeAccessors.get(name)??[]].map(key=>JSON.stringify(key)),`Symbol.${members.symbol}`])exact(hasOwn(name,key),['true;']);
  for(const key of [...(members.methods.includes('toString')?[]:['"toString"']),'"hasOwnProperty"','"absent"',members.symbol==='toStringTag'?'Symbol.toPrimitive':'Symbol.toStringTag'])exact(hasOwn(name,key),['false;']);
  if(members.symbol==='toStringTag')exact(`var r = String(${name}.prototype[Symbol.toStringTag]) + ";";\neval(r);\n`,[name+';']);
 }
},300_000);
