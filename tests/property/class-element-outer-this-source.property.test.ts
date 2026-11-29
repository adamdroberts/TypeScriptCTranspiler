import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,rm,writeFile} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {buildProgram,resolvePackageRoot} from '../../src/program';
import {sourceExpressionTexts} from '../../src/source-value-flow';
import {nodeReferenceSync} from './node-reference';

/* Source analysis of `this` outside a class element's own code. A computed
 * key (of a field, method or accessor) and a class's heritage are evaluated
 * in the code around the class, with its `this`: a module's undefined, not
 * the class's instance or the class. A CommonJS module body's `this` is its
 * exports object, which the graph does not model: a write through it is not
 * a write to the global object. Each partition's possible texts must
 * include what Node prints (or be unknown); the stress nests 64 classes in
 * computed keys. */

async function facts(entry:string,source:string):Promise<readonly string[]|null>{
 await writeFile(entry,source+'\nconsole.log(query);');
 const built=buildProgram({entry,packageRoot:resolvePackageRoot()}),pending:ts.Node[]=[built.entrySourceFile];let expression!:ts.Expression;
 while(pending.length){const node=pending.pop()!;if(ts.isCallExpression(node)&&node.getText().startsWith('console.log(query'))expression=node.arguments[0]!;node.forEachChild(child=>{pending.push(child)});}
 return sourceExpressionTexts(built.program,[expression],{roots:[entry]}).get(expression)??null;
}

const nested=Array.from({length:64},()=>'class { [').join('')+'(query = typeof this)'+Array.from({length:64},()=>'] = 1 }').join('');
const partitions:{file:string;source:string}[]=[
 {file:'field-key.mjs',source:'let query = "none"; class C { [(query = typeof this)] = 1; } new C();'},
 {file:'method-key.mjs',source:'let query = "none"; class C { [(query = typeof this)]() {} }'},
 {file:'static-key.mjs',source:'let query = "none"; class C { static [(query = typeof this)] = 1; }'},
 {file:'heritage.mjs',source:'let query = "none"; class C extends (query = typeof this, Object) {}'},
 {file:'field-initializer.mjs',source:'let query = "none"; class C { f = (query = typeof this); } new C();'},
 {file:'exports.cjs',source:'this.answer = "x"; let query = String(globalThis.answer);'},
 {file:'nested.mjs',source:'let query = "none"; const N = '+nested+';'},
];

test('this in computed keys, heritage and CommonJS bodies is the surrounding code\'s',async()=>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-outer-this-'));
 try{
  for(const {file,source} of partitions){
   const entry=join(root,file);
   const proof=await facts(entry,source);
   const node=nodeReferenceSync(['node',entry],{stdout:'pipe',stderr:'pipe',timeout:60_000});
   expect({file,code:node.exitCode,stderr:node.stderr.toString()}).toEqual({file,code:0,stderr:''});
   const actual=node.stdout.toString().replace(/\n$/,'');
   expect({file,sound:proof===null||proof.includes(actual)}).toEqual({file,sound:true});
  }
 }finally{await rm(root,{recursive:true,force:true});}
},600_000);
