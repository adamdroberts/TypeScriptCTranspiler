import {expect,test} from 'bun:test';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* An object with many properties finds its keys through a hash index of its
 * property list (runtime/tsc_object.c object_find): appends extend the index,
 * deletes drop it and the next lookup rebuilds it. Generated programs drive
 * objects past the index threshold with interleaved defines, assignments,
 * deletes, redefinitions (data, accessor, non-configurable), String, numeric
 * and Symbol keys, keys that collide in spelling but not in code units, and
 * the global object, and fold every observation (lookups of present and
 * absent keys, `in`, hasOwn, own-key order, descriptors, delete results)
 * into a checksum compared with Node. Own-key lists keep only the keys the
 * program writes: a host may give its global object others (Node's
 * Symbol.toStringTag), which ES2026 does not define. One program grows a single object to
 * 100,000 keys and deletes from it while reading (the stress input). */

function rng(seed:number):()=>number{
 let state=seed>>>0;
 return()=>{state=(state+0x6d2b79f5)>>>0;let t=state;t=Math.imul(t^(t>>>15),t|1);t^=t+Math.imul(t^(t>>>7),t|61);return((t^(t>>>14))>>>0)/4294967296;};
}
function program(random:()=>number,objects:number,steps:number):string{
 let text=`var out = [], hash = 0, symbols = [Symbol("a"), Symbol("b"), Symbol.iterator];
function fold(value) { var s = String(value); for (var i = 0; i < s.length; i++) hash = (Math.imul(hash, 31) + s.charCodeAt(i)) >>> 0; }
function key(n) { return n % 7 === 0 ? symbols[n % 3] : n % 5 === 0 ? n % 100 : n % 3 === 0 ? "k\\u00e9" + n : "k" + n; }
function observe(o, n) {
  var k = key(n);
  fold(o[k]); fold(k in o); fold(Object.prototype.hasOwnProperty.call(o, k));
  var d = Object.getOwnPropertyDescriptor(o, k); fold(d ? [d.value, d.writable, d.enumerable, d.configurable, typeof d.get].join() : "none");
}
`;
 for(let index=0;index<objects;index++){
  const target=random()<0.2?'globalThis':`o${index}`;
  text+=`${target===`o${index}`?`var o${index} = {};\n`:''}for (var step = 0; step < ${steps}; step++) {\n`;
  const op=()=>{
   const r=random(),n=`(step * ${1+Math.floor(random()*7)} + ${Math.floor(random()*50)}) % ${8+Math.floor(random()*steps)}`;
   if(r<0.35)return `${target}[key(${n})] = step;`;
   if(r<0.5)return `fold(delete ${target}[key(${n})]);`;
   if(r<0.6)return `try { Object.defineProperty(${target}, key(${n}), { get: function () { return step; }, configurable: true }); } catch (e) { fold(e.constructor.name); }`;
   if(r<0.65)return `try { Object.defineProperty(${target}, key(${n}), { value: step, configurable: false }); } catch (e) { fold(e.constructor.name); }`;
   return `observe(${target}, ${n});`;
  };
  text+=`  ${op()}\n  ${op()}\n  ${op()}\n}\n`;
  text+=`fold(Reflect.ownKeys(${target}).filter(function (k) { return typeof k === "symbol" ? symbols.indexOf(k) >= 0 : /^(k|\\d)/.test(k); }).map(String).join());\nout.push(${index} + ":" + hash);\n`;
 }
 return text+'console.log(out.join("\\n"));\n';
}
async function compare(name:string,source:string):Promise<void>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-object-index-'));
 try{
  const entry=join(root,'main.js');await writeFile(entry,source);
  const node=nodeReferenceSync(['node',entry],{stdout:'pipe',stderr:'pipe',timeout:300000});
  expect({name,code:node.exitCode,stderr:node.stderr.toString()}).toEqual({name,code:0,stderr:''});
  const diagnostics:string[]=[],output=join(root,'program');
  const built=await compile({entry,output,buildDir:join(root,'build'),diagnosticWriter:x=>diagnostics.push(x)});
  expect({name,code:built.exitCode,diagnostics}).toEqual({name,code:0,diagnostics:[]});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:300000});
  expect({name,code:native.exitCode,stderr:native.stderr.toString(),stdout:native.stdout.toString()}).toEqual({name,code:0,stderr:'',stdout:node.stdout.toString()});
 }finally{await rm(root,{recursive:true,force:true});}
}

test('objects past the index threshold keep every key operation exact',async()=>{
 await compare('objects',program(rng(0x0b1ec7),10,200));
},1200000);

test('one object grown to 100,000 keys and deleted from while read',async()=>{
 await compare('stress',`var o = {}, hash = 0;
for (var i = 0; i < 100000; i++) o["k" + i] = i;
for (var i = 0; i < 100000; i += 3) delete o["k" + i];
for (var i = 0; i < 100000; i += 7) o["k" + i] = -i;
for (var i = 0; i < 100000; i++) { var v = o["k" + i]; hash = (Math.imul(hash, 31) + (v === undefined ? 7 : v)) >>> 0; }
var keys = Object.keys(o);
console.log(hash, keys.length, keys[0], keys[keys.length - 1], keys[50000]);
`);
},1200000);
