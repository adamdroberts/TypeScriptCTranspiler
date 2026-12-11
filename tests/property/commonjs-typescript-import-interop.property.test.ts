import {nodeReferenceSync} from './node-reference';
import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,rm,writeFile} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {compile} from '../../src/compile';

/* A TypeScript file in a CommonJS package scope is emitted as CommonJS, and
 * TypeScript 7 always emits it with esModuleInterop (6.0 deprecated `false`,
 * 7 removed it): an import declaration reads its bindings from one holder,
 * module.exports for named bindings only, __importDefault(module.exports)
 * for a default only, __importStar(module.exports) for a namespace or a
 * default with other bindings. The holder is module.exports itself when it
 * carries a truthy __esModule; otherwise __importStar's holder is a fresh
 * object with a getter (or a kept non-writable, non-configurable data
 * descriptor) per own key but "default", plus "default". The reference is
 * Node running TypeScript's own CommonJS emit of the same source. */

// Export shapes, by what decides the helpers' results.
const shapes=[
 "exports.a='A';exports.default=function(){return 'D';};",
 "Object.defineProperty(exports,'__esModule',{value:true});exports.a='A';exports.default=function(){return 'D';};",
 "Object.defineProperty(exports,'__esModule',{get(){return 1;}});exports.a='A';exports.default=function(){return 'D';};",
 // Strict: a non-strict function owns legacy caller/arguments accessors here
 // (AddRestrictedFunctionProperties), which Node's functions do not.
 "'use strict';module.exports=function(){return 'F';};module.exports.a='A';",
 "Object.defineProperty(exports,'a',{value:'A'});exports.b='B';",
 "let value='A';Object.defineProperty(exports,'a',{get(){return value;},enumerable:true,configurable:true});exports.set=function(next){value=next;};",
 "exports.__esModule=0;exports.a='A';",
];
// Import forms, by which helper TypeScript selects.
const forms:[string,(k:number)=>string,(k:number)=>string][]=[
 ['default',k=>`d${k}`,k=>`{d:show(d${k})}`],
 ['named',k=>`{a as a${k}}`,k=>`{a:show(a${k})}`],
 ['default-named',k=>`d${k}, {a as a${k}}`,k=>`{d:show(d${k}),a:show(a${k})}`],
 ['namespace',k=>`* as ns${k}`,k=>`{ns:space(ns${k},r${k})}`],
 ['default-namespace',k=>`d${k}, * as ns${k}`,k=>`{d:show(d${k}),ns:space(ns${k},r${k})}`],
 ['default-specifier',k=>`{default as e${k}}`,k=>`{e:show(e${k})}`],
];
const helpers=`function show(value:any):string{return typeof value==='function'?'fn:'+value():typeof value==='object'&&value?'object:'+Object.keys(value).join(','):String(value);}
function space(ns:any,required:any):any{return {same:ns===required,keys:Object.keys(ns),own:Object.getOwnPropertyNames(ns).map(key=>{const d=Object.getOwnPropertyDescriptor(ns,key)!;return key+':'+(d.get?'get':'value')+(d.enumerable?'e':'')+(d.writable?'w':'')+(d.configurable?'c':'');}),a:show(ns.a),def:ns.default===required};}
`;

function program(width:number):{files:Record<string,string>;main:string}{
 const files:Record<string,string>={'package.json':'{"type":"commonjs"}'};let imports='',body='';
 for(let k=0;k<width;k++){
  const shape=shapes[k%shapes.length]!,[,binding,read]=forms[Math.floor(k/shapes.length)%forms.length]!;
  files[`m${k}.cjs`]=shape;
  imports+=`import ${binding(k)} from './m${k}.cjs';\n`;
  body+=`const r${k}=require('./m${k}.cjs');console.log(${k},JSON.stringify(${read(k)}));\ntry{r${k}.a='changed';}catch(error){}if(typeof r${k}.set==='function')r${k}.set('set');console.log(${k},JSON.stringify(${read(k)}));\n`;
 }
 return {files,main:`// @ts-nocheck\n${imports}${helpers}${body}`};
}

async function compare(width:number,label:string):Promise<void>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-commonjs-typescript-interop-'));
 try{
  const {files,main}=program(width);
  for(const [name,text] of Object.entries(files))await writeFile(join(root,name),text);
  const reference=join(root,'reference.cjs');
  await writeFile(reference,ts.transpileModule(main,{compilerOptions:{target:ts.ScriptTarget.ESNext,module:ts.ModuleKind.CommonJS,esModuleInterop:true}}).outputText);
  const node=nodeReferenceSync(['node','-e','const fs=require("node:fs");console.log=(...v)=>fs.writeSync(1,v.map(String).join(" ")+"\\n");require(process.argv[1]);',reference],{stdout:'pipe',stderr:'pipe',timeout:120000});
  expect({label,code:node.exitCode,stderr:node.stderr.toString()}).toEqual({label,code:0,stderr:''});
  const entry=join(root,'main.ts'),output=join(root,'program'),diagnostics:string[]=[];await writeFile(entry,main);
  const result=await compile({entry,output,noGc:false,buildDir:join(root,'build'),diagnosticWriter:m=>diagnostics.push(m)});
  expect({label,code:result.exitCode,diagnostics}).toEqual({label,code:0,diagnostics:[]});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:120000});
  const expected=node.stdout.toString().split('\n'),actual=native.stdout.toString().split('\n');
  expect({label,code:native.exitCode,stderr:native.stderr.toString()}).toEqual({label,code:0,stderr:''});
  expect({label,differences:actual.map((line,index)=>line===expected[index]?null:{actual:line,expected:expected[index]}).filter(Boolean)}).toEqual({label,differences:[]});
  expect(actual.length).toBe(expected.length);
 }finally{await rm(root,{recursive:true,force:true});}
}

test('every import form of every export shape reads what TypeScript 7 emit reads',async()=>{
 await compare(shapes.length*forms.length,'shapes x forms');
},1_200_000);

test('a namespace import of a module with two hundred keys, sixty-four times',async()=>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-commonjs-typescript-interop-stress-'));
 try{
  let module='';for(let key=0;key<200;key++)module+=`exports.k${key}=${key};`;
  let main='// @ts-nocheck\n';for(let index=0;index<64;index++)main+=`import * as ns${index} from './wide.cjs';\n`;
  main+=`const all=[${Array.from({length:64},(_,index)=>`ns${index}`).join(',')}];const wide=require('./wide.cjs');wide.k199='late';\n`;
  main+="console.log(new Set(all).size,all.every(ns=>Object.keys(ns).length===201&&ns.k199==='late'&&ns.default===wide&&ns!==wide));\n";
  await writeFile(join(root,'package.json'),'{"type":"commonjs"}');await writeFile(join(root,'wide.cjs'),module);
  const reference=join(root,'reference.cjs');
  await writeFile(reference,ts.transpileModule(main,{compilerOptions:{target:ts.ScriptTarget.ESNext,module:ts.ModuleKind.CommonJS,esModuleInterop:true}}).outputText);
  const node=nodeReferenceSync(['node','-e','const fs=require("node:fs");console.log=(...v)=>fs.writeSync(1,v.map(String).join(" ")+"\\n");require(process.argv[1]);',reference],{stdout:'pipe',stderr:'pipe',timeout:120000});
  expect({code:node.exitCode,stdout:node.stdout.toString()}).toEqual({code:0,stdout:'64 true\n'});
  const entry=join(root,'main.ts'),output=join(root,'program'),diagnostics:string[]=[];await writeFile(entry,main);
  const result=await compile({entry,output,noGc:false,buildDir:join(root,'build'),diagnosticWriter:m=>diagnostics.push(m)});
  expect({code:result.exitCode,diagnostics}).toEqual({code:0,diagnostics:[]});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:120000});
  expect({code:native.exitCode,stderr:native.stderr.toString(),stdout:native.stdout.toString()}).toEqual({code:0,stderr:'',stdout:'64 true\n'});
 }finally{await rm(root,{recursive:true,force:true});}
},1_200_000);
