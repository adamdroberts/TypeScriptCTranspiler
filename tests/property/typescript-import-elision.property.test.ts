import {nodeReferenceSync} from './node-reference';
import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,mkdir,readdir,rm,writeFile} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {compile} from '../../src/compile';

/* TypeScript import elision (verbatimModuleSyntax off, TypeScript 7's
 * default): an import binding a TypeScript file never references as a
 * value, and an `export {...}` specifier that names no value, is dropped
 * from the emit; a declaration left with no binding is dropped whole, so its
 * module is never requested and never evaluates. Each import declaration of
 * a generated program names its own module, which logs when it evaluates, so
 * the evaluation log shows exactly which declarations survive. The reference
 * is Node running TypeScript's own full-program emit of the same files, in
 * an ES module package scope and a CommonJS one, with the importer checked
 * and under `// @ts-nocheck` (the checker skips the file; TypeScript's
 * emitter then marks its references itself). */

type Usage='value'|'type'|'none'|'reexport';
const usages:Usage[]=['value','type','none','reexport'];
interface Binding {readonly local:string;readonly value:string|null;readonly type:string}
// Import forms, by the bindings TypeScript's elision decides separately.
const forms:[string,(k:number)=>string|null,(k:number)=>Binding[]][]=[
 ['default',k=>`d${k}`,k=>[{local:`d${k}`,value:`d${k}`,type:`typeof d${k}`}]],
 ['named',k=>`{v as v${k}}`,k=>[{local:`v${k}`,value:`v${k}`,type:`typeof v${k}`}]],
 ['interface',k=>`{T as T${k}}`,k=>[{local:`T${k}`,value:null,type:`T${k}`}]],
 ['inline-type',k=>`{type T as T${k}, v as v${k}}`,k=>[{local:`v${k}`,value:`v${k}`,type:`typeof v${k}`}]],
 ['namespace',k=>`* as ns${k}`,k=>[{local:`ns${k}`,value:`ns${k}.v`,type:`typeof ns${k}.v`}]],
 ['default-named',k=>`d${k}, {v as v${k}}`,k=>[{local:`d${k}`,value:`d${k}`,type:`typeof d${k}`},{local:`v${k}`,value:`v${k}`,type:`typeof v${k}`}]],
 ['empty',()=>'{}',()=>[]],
 ['bare',()=>null,()=>[]],
 ['import-type',k=>`type {T as T${k}}`,()=>[]],
];
// Re-export declarations, each of its own module.
const reexports:((k:number)=>string)[]=[
 k=>`export {v as ev${k}} from './m${k}.js';`,
 k=>`export {T as eT${k}} from './m${k}.js';`,
 k=>`export * from './m${k}.js';`,
 k=>`export * as ens${k} from './m${k}.js';`,
 k=>`export type {T as tT${k}} from './m${k}.js';`,
];

const exporter=(k:number)=>`console.log('evaluate m${k}');\nexport const v=${k};\nexport default ${k}+100;\nexport interface T {readonly x:number}\n`;

function program(nocheck:boolean):{files:Record<string,string>;main:string}{
 const files:Record<string,string>={};let imports='',body='',k=0;
 for(const [,clause,bindings] of forms)for(let use=0;use<usages.length;use++,k++){
  files[`m${k}.ts`]=exporter(k);
  const written=clause(k);imports+=written===null?`import './m${k}.js';\n`:`import ${written} from './m${k}.js';\n`;
  bindings(k).forEach((binding,index)=>{
   const usage=usages[(use+index)%usages.length]!;
   if(usage==='value'&&binding.value)body+=`console.log('use ${k}',${binding.value});\n`;
   else if(usage==='value'||usage==='type')body+=`type U${k}_${index}=${binding.type};\n`;
   else if(usage==='reexport')body+=`export {${binding.local}};\n`;
  });
 }
 for(const reexport of reexports){files[`m${k}.ts`]=exporter(k);imports+=reexport(k)+'\n';k++;}
 return {files,main:`${nocheck?'// @ts-nocheck\n':''}${imports}${body}console.log('main');\n`};
}

function stress():{files:Record<string,string>;main:string}{
 // 256 modules: every third binding is read inside 300 nested blocks, the
 // others are named only in type positions at the same depth.
 const files:Record<string,string>={};let imports='',inner='',sum:string[]=[];
 for(let k=0;k<256;k++){files[`m${k}.ts`]=exporter(k);imports+=`import {v as v${k}} from './m${k}.js';\n`;if(k%3===0)sum.push(`v${k}`);else inner+=`type U${k}=typeof v${k};\n`;}
 const depth=300;
 return {files,main:`${imports}${'{\n'.repeat(depth)}${inner}console.log('sum',${sum.join('+')});\n${'}\n'.repeat(depth)}console.log('main');\n`};
}

async function emittedFiles(directory:string):Promise<string[]>{return (await readdir(directory)).filter(name=>/\.m?js$/.test(name));}

async function compare(label:string,scope:'module'|'commonjs',source:{files:Record<string,string>;main:string}):Promise<void>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-typescript-import-elision-'));
 try{
  const main=scope==='module'?'main.mts':'main.ts',packageJson=`{"type":"${scope}"}`;
  await writeFile(join(root,'package.json'),packageJson);
  for(const [name,text] of Object.entries(source.files))await writeFile(join(root,name),text);
  await writeFile(join(root,main),source.main);
  const out=join(root,'out');await mkdir(out);await writeFile(join(out,'package.json'),packageJson);
  // JavaScript modules run as written beside TypeScript's output.
  for(const [name,text] of Object.entries(source.files))if(!name.endsWith('.ts'))await writeFile(join(out,name),text);
  const reference=ts.createProgram([join(root,main)],{target:ts.ScriptTarget.ESNext,module:ts.ModuleKind.NodeNext,moduleResolution:ts.ModuleResolutionKind.NodeNext,outDir:out,rootDir:root,skipLibCheck:true});
  const emitted=reference.emit();
  expect({label,skipped:emitted.emitSkipped}).toEqual({label,skipped:false});
  expect({label,emitted:(await emittedFiles(out)).length}).toEqual({label,emitted:Object.keys(source.files).length+1});
  const node=nodeReferenceSync(['node',join(out,scope==='module'?'main.mjs':'main.js')],{stdout:'pipe',stderr:'pipe',timeout:120000});
  expect({label,code:node.exitCode,stderr:node.stderr.toString()}).toEqual({label,code:0,stderr:''});
  const output=join(root,'program'),diagnostics:string[]=[];
  const result=await compile({entry:join(root,main),output,noGc:false,buildDir:join(root,'build'),diagnosticWriter:m=>diagnostics.push(m)});
  expect({label,code:result.exitCode,diagnostics}).toEqual({label,code:0,diagnostics:[]});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:120000});
  expect({label,code:native.exitCode,stderr:native.stderr.toString()}).toEqual({label,code:0,stderr:''});
  expect({label,stdout:native.stdout.toString()}).toEqual({label,stdout:node.stdout.toString()});
 }finally{await rm(root,{recursive:true,force:true});}
}

for(const scope of ['module','commonjs'] as const)for(const nocheck of [false,true]){
 test(`every import form and binding use evaluates what TypeScript's emit keeps (${scope}${nocheck?', @ts-nocheck':''})`,async()=>{
  await compare(`${scope}${nocheck?' nocheck':''}`,scope,program(nocheck));
 },1_200_000);
}

test('256 imports read or typed 300 blocks deep evaluate only the read modules',async()=>{
 await compare('stress','module',stress());
},1_200_000);

test('an elided import beside dynamic imports of Modules that fail to load',async()=>{
 // A failed Module's original source is bound by the checker that decides
 // elision; its namespace must still read no binding of it.
 const files:Record<string,string>={
  'helper.ts':"console.log('evaluate helper');\nexport const h=5;\nexport interface I {readonly x:number}\n",
  'unused.ts':"console.log('evaluate unused');\nexport const u=1;\n",
  'parse.mjs':'export const value=;\n',
  'side.mjs':"globalThis.loadEffects+='side';export const value=17;\n",
  'parent.mjs':"import './side.mjs';import './parse.mjs';globalThis.loadEffects+='parent';export const value=19;\n",
  'cycle.mjs':"import './parent.mjs';import './other.mjs';globalThis.loadEffects+='cycle';export const value=23;\n",
  'other.mjs':"import './cycle.mjs';globalThis.loadEffects+='other';export const value=29;\n",
 };
 const main="import {h, type I} from './helper.js';\nimport {u} from './unused.js';\nconst g=globalThis as any;g.loadEffects='';\n"+
  "async function main(){for(const request of ['./parse.mjs','./parent.mjs','./cycle.mjs']){try{await import(request);console.log('missing',request);}catch(error){console.log('rejected',request,(error as Error).name,g.loadEffects==='');}}\n"+
  "console.log('healthy',(await import('./side.mjs')).value,h);}\nmain();\n";
 await compare('failing modules','module',{files,main});
},1_200_000);
