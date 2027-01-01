import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A String wrapper whose text the analysis cannot prove (ES2026 10.4.3)
 * still owns only its index keys, whose values are one-code-unit Strings,
 * and a Number "length"; every other key is %String.prototype%'s. A read
 * of it under any key therefore never yields an object other than a
 * String.prototype member (a function), and its length is a Number. The
 * text comes from a native (Math.random), the wrapper from Object() or new
 * String(), and the key is a literal index, "length", a method name or a
 * key the analysis cannot prove. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-string-wrapper-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}

const wrappers=['Object(String(Math.random()))','new String(Math.random())'];
const keys=['0','"length"','"charAt"','String(Math.random())'];
test('a wrapper of unproven text yields no object other than a method',async()=>{
 for(const wrapper of wrappers)for(const key of keys){
  const source=`var w = ${wrapper};\nvar v = w[${key}];\neval(typeof v === "object" && v !== null ? "X;" : "A;");\n`;
  expect({source,admitted:await choices(source)}).toEqual({source,admitted:['A;']});
 }
},900_000);

test('a wrapper of unproven text has a Number length',async()=>{
 for(const wrapper of wrappers){
  const source=`var w = ${wrapper};\neval(typeof w.length === "number" ? "N;" : "X;");\n`;
  expect({source,admitted:await choices(source)}).toEqual({source,admitted:['N;']});
 }
},300_000);

// A wrapper of a literal text from each construction form (ToObject, the
// String constructor, Reflect.construct, a subclass) reads exactly what
// the evaluated expression gives: its index Strings, its length, absence.
const forms=[(t:string)=>`Object(${t})`,(t:string)=>`new String(${t})`,(t:string)=>`Reflect.construct(String, [${t}])`,(t:string)=>`new (class extends String {})(${t})`];
test('a wrapper of a literal text reads what evaluation gives',async()=>{
 for(const text of ['""','"ab"'])for(const form of forms)for(const key of ['0','1','"length"']){
  const expression=`${form(text)}[${key}]`,expected=`"${typeof (0,eval)(expression)}";`;
  const source=`var v = ${expression};\neval('"' + typeof v + '";');\n`;
  expect({source,admitted:await choices(source)}).toEqual({source,admitted:[expected]});
 }
},900_000);

// One base accumulating many objects, read under a key the analysis cannot
// prove, then under every literal key: each base value is read once per key.
test('many objects in one base stay precise under computed reads',async()=>{
 const depth=200;
 let body='var all = [];\n';
 for(let index=0;index<depth;index++)body+=`all.push({k${index}: "v${index};"});\n`;
 const source=`${body}function pick(o, k) { return o[k]; }\nvar u = String(Math.random());\nfor (var i = 0; i < all.length; i++) pick(all[i], u);\nvar r = pick(all[${depth-1}], "k${depth-1}");\neval(typeof r === "string" ? "S;" : "X;");\n`;
 const admitted=await choices(source);
 expect(admitted).toContain('S;');
},600_000);

// One site that may construct a String wrapper or a TypedArray makes one
// owner: a read under an unproven key gives both the String's index values
// and the TypedArray's elements. Each program selects by the type Node 26
// reads (a Number element, a one-code-unit String).
test('a site making a String wrapper or a TypedArray reads both',async()=>{
 for(const [constructors,actual] of [['Int8Array:String','N;'],['String:Int8Array','S;']] as const){
  const source=`var C = Math.random() < 2 ? ${constructors};\nvar w = new C(2);\nvar v = w[String(Math.floor(Math.random()))];\neval(typeof v === "number" ? "N;" : typeof v === "string" ? "S;" : "A;");\n`;
  expect({source,sound:(await choices(source))?.includes(actual)}).toEqual({source,sound:true});
 }
},300_000);
