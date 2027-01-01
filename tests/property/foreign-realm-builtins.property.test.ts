import {nodeReferenceSync} from './node-reference';
import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,rm,writeFile} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {compile} from '../../src/compile';
import {sourceConstructorInvocations,sourceEvaluationInvocations} from '../../src/source-value-flow';
import {parseHostObservation} from '../test262/protocol';

/* Another Realm's built-ins (CreateIntrinsics, ES2026 9.3.2) have the same
 * algorithms as this Realm's; only their identity and their Realm differ.
 * Values they produce (typeof results, iterator results, callbacks' results)
 * decide eval sources exactly as this Realm's would, and the
 * Function-family constructors reached through them (a foreign built-in's or
 * literal's `constructor` chain, a foreign generator's prototype) are
 * Function constructors whose sources the analysis must list. Each partition
 * runs natively and matches Node with a created Realm; the structural
 * comparison is a recursive walk over a foreign iterator result (the
 * harness deepEqual shape), followed by an eval. */

const names=['String','Array','Map','Set','Symbol','Object','Number','Boolean','BigInt','Promise','RegExp','Date','JSON','Math','Reflect','ArrayBuffer','DataView','Uint8Array','Float64Array','Error','TypeError','Proxy','WeakMap','WeakRef','Iterator','Atomics'];

function subject():string {
 return `// @ts-nocheck
 const out=print,g=$262.createRealm().global;
 const names=${JSON.stringify(names)};
 for(const name of names)out(eval('"'+name+':'+typeof g[name]+'"'));
 const it=g.eval('"xy"[Symbol.iterator]()');const first=it.next();
 out(eval('"iterator:'+typeof first.value+':'+first.done+'"'));
 const own=""[Symbol.iterator](),cross=own.next.call(g.eval('"z"[Symbol.iterator]()'));
 out(eval('"cross:'+typeof cross.value+':'+cross.done+'"'));
 const viaObject=g.Object.constructor;out(viaObject('return 1+1')());out(viaObject('return globalThis')()===g);
 const viaClosure=g.eval('(function(){})').constructor;out(viaClosure('return globalThis')()===g);
 const viaLiteral=g.eval('({})').constructor.constructor;out(viaLiteral('return 3*3')());
 const GeneratorFunction=Object.getPrototypeOf(g.eval('(function*(){})')).constructor;out(GeneratorFunction('yield 4')().next().value);
 g.eval('String.prototype.pick = function () { return "6*7"; };');out(eval(g.eval('"".pick()')));
 const doubled=g.Array.prototype.map.call([1,2],function(x){return x*2;});out(eval(doubled.length===2?'"mapped"':'"other"'));
 let w="1";g.Number(1);g.Array(1,2);out(eval('"exact:'+w+'"'));
 function same(a,b){if(typeof a!==typeof b)return false;if(a===null||typeof a!=="object")return a===b;for(const key of Object.keys(b))if(!same(a[key],b[key]))return false;return true;}
 const result=own.next.call(g.eval('"x"[Symbol.iterator]()'));
 out(eval(same(result,{value:"x",done:false})?'"structural:equal"':'"structural:different"'));
 `;
}

test('another Realm\'s built-ins keep eval and Function sources finite and listed',()=>{
 const program=(source:string)=>{const name='/virtual/foreign-realm/main.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
  host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
  return {program:ts.createProgram([name],options,host),roots:[name]};};
 const typed=program(`var g=$262.createRealm().global;eval('"'+typeof g.Map+'"');eval('"'+typeof g.JSON+'"');`);
 expect(sourceEvaluationInvocations(typed.program,{host:'test262',roots:typed.roots}).map(call=>call.choices)).toEqual([['"function"'],['"object"']]);
 for(const reach of ['g.Object.constructor','g.Array.prototype.map.constructor','Object.getPrototypeOf(g.Object).constructor']){
  const constructed=program(`var g=$262.createRealm().global;var F=${reach};F('return 1+1');`);
  const sources=sourceConstructorInvocations(constructed.program,{host:'test262',roots:constructed.roots});
  expect({reach,sources:sources.flatMap(call=>call.choices??[['unknown']]).map(list=>list.join(','))}).toEqual({reach,sources:['return 1+1']});
 }
});

test('another Realm\'s built-ins match Node through typed and erased native execution',async()=>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-foreign-realm-builtins-'));
 const erase=(source:string)=>ts.transpileModule(source,{compilerOptions:{target:ts.ScriptTarget.ESNext,module:ts.ModuleKind.None}}).outputText;
 try{
  const oracle=join(root,'oracle.js');await writeFile(oracle,erase(subject()));
  const node=nodeReferenceSync(['node','-e','const fs=require("node:fs"),vm=require("node:vm");globalThis.print=(value)=>fs.writeSync(1,String(value)+"\\n");globalThis.$262={createRealm(){return{global:vm.runInNewContext("globalThis")};}};vm.runInThisContext(fs.readFileSync(process.argv[1],"utf8"));',oracle],{stdout:'pipe',stderr:'pipe',timeout:120000});
  expect({code:node.exitCode,stderr:node.stderr.toString()}).toEqual({code:0,stderr:''});
  const expected=node.stdout.toString().trimEnd().split('\n');expect(expected.at(-1)).toBe('structural:equal');
  for(const typed of [true,false])for(const noGc of [false,true]){
   const entry=join(root,`main-${typed}-${noGc}.${typed?'ts':'js'}`),output=entry+'-native',diagnostics:string[]=[];
   await writeFile(entry,typed?subject():erase(subject()));
   const started=performance.now();
   const result=await compile({entry,output,noGc,buildDir:output+'-build',moduleRoots:[entry],initializationEntries:[entry],test262Observation:{kind:'test262-native-observation',scenarioId:'property/foreign-realm-builtins.js#sloppy',setupEntries:[],testEntry:entry,async:false},diagnosticWriter:message=>diagnostics.push(message)});
   expect({typed,noGc,code:result.exitCode,diagnostics:diagnostics.join('')}).toEqual({typed,noGc,code:0,diagnostics:''});
   expect({typed,noGc,fast:(performance.now()-started)/1000<240}).toEqual({typed,noGc,fast:true});
   const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:120000,env:{...process.env,GC_FREE_SPACE_DIVISOR:'100'}});
   expect({typed,noGc,code:native.exitCode,stderr:native.stderr.toString()}).toEqual({typed,noGc,code:0,stderr:''});
   const observed=parseHostObservation(JSON.parse(native.stdout.toString()));expect(observed.kind).toBe('normal');
   expect((observed.stdout??'').trimEnd().split('\n')).toEqual(expected);
  }
 }finally{await rm(root,{recursive:true,force:true});}
},1_800_000);
