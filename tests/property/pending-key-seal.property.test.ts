import {expect,test} from 'bun:test';
import ts from 'typescript';
import {existsSync,readFileSync} from 'node:fs';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {defaultCacheRoot} from '../test262/model';

/* A computed read whose key waits on a cell that never receives a value
 * (here the identifier scanner of Test262's nativeFunctionMatcher.js, whose
 * `pos`/`end` arithmetic runs through closures over a native function's
 * text) must not be sealed as an unknown value before that key's own empty
 * inputs are: keys close first, so the read yields its key domain's values
 * (one-code-unit Strings or undefined) and the regular-expression tests over
 * them run no program code. The program evaluates one literal source after
 * validating every function Math and Object own, so the finite eval graph is
 * exactly that source. The harness comes from the pinned Test262 checkout
 * the conformance runner uses. */

const harness=join(defaultCacheRoot,'test262','harness');
const present=existsSync(join(harness,'nativeFunctionMatcher.js'));

test.skipIf(!present)('a read keyed by a still-pending key settles before empty facts are sealed',async()=>{
 const read=(name:string)=>readFileSync(join(harness,name),'utf8');
 const source=["var w='1';",read('assert.js'),read('sta.js'),read('nativeFunctionMatcher.js'),
  "[Math,Object].forEach(function(ns){var fns=Object.getOwnPropertyDescriptors(ns);Reflect.ownKeys(fns).forEach(function(k){var d=fns[k];if(typeof d.value==='function')assertNativeFunction(d.value,String(k));});});",
  `eval("print('"+w+"')");`].join('\n');
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-pending-key-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  const started=performance.now();
  const choices=sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
  expect({choices,fast:(performance.now()-started)/1000<120}).toEqual({choices:["print('1')"],fast:true});
 }finally{await rm(directory,{recursive:true,force:true});}
},300_000);
