import {nodeReferenceSync} from './node-reference';
import {expect,test} from 'bun:test';
import {mkdtemp,rm,writeFile} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {compile} from '../../src/compile';

/* In a CommonJS JavaScript source, `module.exports = owner` makes the
 * TypeScript checker merge the binding `owner` with the module's export
 * symbol, lazily: once something resolves the module (here a shorthand
 * property or a write through the original exports object), its identifier
 * reads a transient merged symbol instead of the binder's. The binding is
 * still one Module binding cell: every kind of declaration compiles and the
 * importer reads what Node reads. */

const declarations=[
 'const owner={v:1};',
 'let owner={v:1};',
 'var owner={v:1};',
 'function owner(){return 1;}owner.v=1;',
 'class owner{static v=1;}',
];
// Statements that make the checker resolve the module before the emitter
// reads the binding.
const triggers=[
 '',
 "const original=exports,initial=this;const holder={initial,original};original.detached=true;",
 'const original=exports;original.detached=true;const holder={original};',
];

async function compare(modules:string[],label:string):Promise<void>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-commonjs-export-assignment-'));
 try{
  await writeFile(join(root,'package.json'),'{"type":"commonjs"}');
  let main='// @ts-nocheck\n';
  for(const [index,source] of modules.entries()){
   await writeFile(join(root,`m${index}.cjs`),source);
   main+=`{const m=require('./m${index}.cjs');console.log(${index},typeof m,m.v,m.detached,JSON.stringify(Object.keys(m)));}\n`;
  }
  const entry=join(root,'main.ts');await writeFile(entry,main);
  await writeFile(join(root,'reference.cjs'),main.replace('// @ts-nocheck\n',''));
  const node=nodeReferenceSync(['node','-e','const fs=require("node:fs");console.log=(...v)=>fs.writeSync(1,v.map(String).join(" ")+"\\n");require(process.argv[1]);',join(root,'reference.cjs')],{stdout:'pipe',stderr:'pipe',timeout:120000});
  expect({label,code:node.exitCode,stderr:node.stderr.toString()}).toEqual({label,code:0,stderr:''});
  const output=join(root,'program'),diagnostics:string[]=[];
  const result=await compile({entry,output,noGc:false,buildDir:join(root,'build'),diagnosticWriter:m=>diagnostics.push(m)});
  expect({label,code:result.exitCode,diagnostics}).toEqual({label,code:0,diagnostics:[]});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:120000});
  expect({label,code:native.exitCode,stderr:native.stderr.toString(),stdout:native.stdout.toString()}).toEqual({label,code:0,stderr:'',stdout:node.stdout.toString()});
 }finally{await rm(root,{recursive:true,force:true});}
}

test('every declaration kind assigned to module.exports keeps one binding cell',async()=>{
 await compare(triggers.flatMap(trigger=>declarations.map(declaration=>`${trigger}${declaration}module.exports=owner;`)),'kinds x triggers');
},1_200_000);

test('sixty-four merged export bindings in one program',async()=>{
 await compare(Array.from({length:64},(_,index)=>`${triggers[1+index%2]}${declarations[index%declarations.length]}module.exports=owner;`),'stress');
},1_200_000);
