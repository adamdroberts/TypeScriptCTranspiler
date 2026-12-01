import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Reflect.has, Reflect.isExtensible, Reflect.preventExtensions and
 * Reflect.defineProperty (ES2026 28.1) return a Boolean, convert only their
 * key operand (ToPropertyKey) and otherwise run nothing but the target's
 * Proxy trap for the one internal method they perform ([[HasProperty]] also
 * through the target's prototype chain). Every method is generated against
 * a plain target, a Proxy with that method's trap, and an object inheriting
 * from that Proxy, with a primitive key and a key whose toString writes.
 *
 * Each program ends with eval("print('" + w + "|" + result + "')"), so the
 * eval's finite choices are exactly the values the analysis lets reach the
 * global `w` (the effects that ran) and the String of the result. The same
 * program runs here as the oracle: its output must be a choice, every
 * choice must carry a Boolean result, and `w` may only be '1' or a value
 * one of the oracle's effects wrote (no escape to unknown code). */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-reflect-boolean-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}

const methods=[
 {trap:'has',call:(target:string,key:string)=>`Reflect.has(${target}, ${key})`,keyed:true},
 {trap:'defineProperty',call:(target:string,key:string)=>`Reflect.defineProperty(${target}, ${key}, { value: 1, configurable: true })`,keyed:true},
 {trap:'isExtensible',call:(target:string)=>`Reflect.isExtensible(${target})`,keyed:false},
 {trap:'preventExtensions',call:(target:string)=>`Reflect.preventExtensions(${target})`,keyed:false},
] as const;
const targets=[
 {name:'plain',build:()=>'{}'},
 {name:'proxy',build:(trap:string)=>`new Proxy({}, { ${trap}: function (target, a, b) { setW('trap'); return Reflect.${trap}(target, a, b); } })`},
 {name:'inherits',build:(trap:string)=>`Object.create(new Proxy({}, { ${trap}: function (target, a, b) { setW('trap'); return Reflect.${trap}(target, a, b); } }))`},
] as const;
const keys=[{name:'primitive',text:'"x"'},{name:'hostile',text:"{ toString: function () { setW('key'); return 'x'; } }"}] as const;

test('Reflect Boolean natives run only their own traps and key conversion',async()=>{
 for(const method of methods)for(const target of targets)for(const key of method.keyed?keys:keys.slice(0,1)){
  const body=`var w = '1';
function setW(value) { w = value; }
var target = ${target.build(method.trap)};
var result = String(${method.call('target',key.text)});
eval("print('" + w + "|" + result + "')");
`;
  const printed:string[]=[],seen=new Set(['1']);
  new Function('print','seen',body.replace('w = value;','w = value; seen.add(value);'))((text:string)=>printed.push(text),seen);
  const [observed]=printed;
  const result=await choices(body);
  const label={trap:method.trap,target:target.name,key:key.name};
  expect({...label,admitted:result!==null&&result.includes(`print('${observed}')`)}).toEqual({...label,admitted:true});
  const parts=(result??[]).map(choice=>/^print\('([^|]*)\|([^']*)'\)$/.exec(choice));
  expect({...label,parts:parts.every(part=>!!part&&seen.has(part[1]!)&&(part[2]==='true'||part[2]==='false'))}).toEqual({...label,parts:true});
 }
},600_000);
