import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A non-strict function's own legacy `arguments` accessor returns a fresh,
 * unmapped copy of its active call's arguments (or null), and `caller` the
 * non-strict function that made that call (or null). Writes through the copy
 * never reach the parameters, and writes to a parameter never reach a copy
 * taken earlier. Programs take the copy directly, through a computed key and
 * through the accessor fetched with Object.getOwnPropertyDescriptor, write
 * through either side, and evaluate either side. The analysis must admit
 * every source node:vm evaluates and nothing else except the argument's
 * initial "A;": a property write is a weak update, as on any arguments
 * object, but a write on one side must never appear on the other. The caller
 * set is flow-insensitive (every function that calls the receiver anywhere,
 * and null), so a caller program's admitted sources must include node:vm's.
 * V8 keeps both accessors on Function.prototype and this runtime on each
 * non-strict function, so the descriptor form looks at the function first. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-legacy-arguments-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}
function oracle(source:string):string[] {
 const sources:string[]=[];
 const context=vm.createContext({Object,eval:(text:unknown)=>{if(typeof text==='string')sources.push(text);}});
 vm.runInContext(source,context);
 return [...new Set(sources)].sort();
}

const accessor=(fn:string,name:string)=>`(Object.getOwnPropertyDescriptor(${fn}, "${name}") || Object.getOwnPropertyDescriptor(Object.getPrototypeOf(${fn}), "${name}")).get.call(${fn})`;
const reads=['f.arguments','f["argu" + "ments"]',accessor('f','arguments')];
const writes=['','s[0] = "S;";','a = "P;";','s[0] = "S;"; a = "P;";'];
const evaluated=['a','s[0]','s.length === 1 ? s[0] : "L;"'];
test('the legacy arguments accessor returns an unmapped copy of the active call',async()=>{
 for(const read of reads)for(const write of writes)for(const value of evaluated){
  const source=`function f(a) { var s = ${read}; ${write} eval(${value}); }\nf("A;");\n`;
  const admitted=await choices(source),expected=oracle(source);
  expect({source,missing:expected.filter(text=>!admitted?.includes(text)),extra:admitted?.filter(text=>!expected.includes(text)&&text!=='A;')}).toEqual({source,missing:[],extra:[]});
 }
},900_000);

test('the legacy caller accessor names the calling non-strict function',async()=>{
 for(const via of ['g.caller','g["call" + "er"]',accessor('g','caller')]){
  // Two call sites with the same (empty) argument list: each site's
  // enclosing function is a possible caller.
  for(const order of [['h();','g();'],['g();','h();']]){
   const source=`function g() { return ${via}; }\nfunction h() { var c = g(); eval(c === h ? "H;" : "X;"); }\n${order.join('\n')}\n`;
   const admitted=await choices(source);
   expect({source,missing:oracle(source).filter(text=>!admitted?.includes(text))}).toEqual({source,missing:[]});
  }
 }
},300_000);

// Many non-strict functions handed to a native and read through an unknown
// key: their own legacy accessors do not make every caller escape.
test('a long chain of escaped non-strict functions stays precise',async()=>{
 const depth=200;
 let body='';
 for(let index=0;index<depth;index++)body+=`function f${index}(x) { return ${index?`f${index-1}(x)`:'x'}; }\n`;
 const source=`${body}var all = [${Array.from({length:depth},(_,index)=>`f${index}`).join(', ')}];\n`+
  `function pick(o, k) { return o[k]; }\nfor (var i = 0; i < all.length; i++) pick(all[i], String(i));\n`+
  `all.forEach(function (fn) { fn("q"); });\neval(f${depth-1}("R;"));\n`;
 expect(await choices(source)).toEqual(['R;']);
},600_000);
