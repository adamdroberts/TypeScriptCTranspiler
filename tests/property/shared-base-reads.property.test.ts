import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Every read of one base shares that base's value stream: a read under a
 * key the analysis cannot prove reads the base under each key it may hold,
 * and each value the base holds or later gains must still reach every one
 * of those reads. The key is two code units the analysis cannot prove
 * (a numeric String like String(Math.random()) is proven never to be
 * an identifier key). Here the base (pick's parameter) gains its objects one
 * call at a time, after the first read under the unproven key exists. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-shared-base-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}

function objects(width:number):string{
 let body='function pick(o, k) { return o[k]; }\nfunction key() { return String.fromCharCode(Math.random() * 200, Math.random() * 200); }\nvar r = pick({}, key());\n';
 for(let index=0;index<width;index++)body+=`if (Math.random() > 0.5) r = pick({k${index}: "v${index};"}, key());\n`;
 return body;
}

test('an unproven-key read reaches every value a growing base gains',async()=>{
 for(const width of [1,2,5]){
  const admitted=await choices(objects(width)+'eval(r);\n');
  expect(admitted).not.toBeNull();
  for(let index=0;index<width;index++)expect(admitted).toContain(`v${index};`);
 }
},900_000);

test('a literal-key read on the shared base stays exact',async()=>{
 const width=5,source=objects(width)+`var exact = pick({k${width-1}: "v${width-1};"}, "k${width-1}");\neval(exact);\n`;
 const admitted=await choices(source);
 expect(admitted).toContain(`v${width-1};`);
 for(let index=0;index<width-1;index++)expect(admitted).not.toContain(`v${index};`);
},900_000);

test('a high-width base stays sound under an unproven key',async()=>{
 const width=300,admitted=await choices(objects(width)+'eval(r);\n');
 expect(admitted).not.toBeNull();
 for(let index=0;index<width;index++)expect(admitted).toContain(`v${index};`);
},900_000);
