import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A function that writes an enclosing binding from its own value
 * (`eval(x += a)`) sees only the binding's earlier value
 * when it runs at most once; a second run sees its first run's write. The
 * bound counts every invocation the analysis records, however the function
 * is reached: by name, through a parameter or an alias, as a method, by
 * Function.prototype.call, through the global object (a Script's function
 * declaration is a global property), as a conversion method of a unary
 * +, - or ~ operand, or by a native callback. Programs
 * cross that transport and the number of invocations with the form of the
 * write. Every source node:vm evaluates must be admitted (or the site left
 * unproven), and a function invoked once must be proven exactly. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-single-activation-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}
function oracle(source:string):string[] {
 const sources:string[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{if(typeof text==='string')sources.push(text);}});
 vm.runInContext(source,context);
 return [...new Set(sources)].sort();
}

// The observation is the assignment's value: its read of x precedes its write.
const writes=['x += a','x = x + a','x = a + x'];
// Each transport invokes fn `count` times (1 or 2).
const transports:readonly ((count:number)=>string)[]=[
 count=>'fn();'.repeat(count),
 count=>`function t(f) { if (typeof f !== "function") return; ${'f();'.repeat(count)} }\nt(fn);`,
 count=>`var g = fn;\n${'g();'.repeat(count)}`,
 count=>`var o = {m: fn};\n${'o.m();'.repeat(count)}`,
 count=>'fn.call();'.repeat(count),
 count=>`fn();${'globalThis.fn();'.repeat(count-1)}`,
 count=>`function outer(f) { function inner(h) { ${'h();'.repeat(count)} } inner(f); }\nouter(fn);`,
 // A unary +, - or ~ converts its operand once (ToNumber, ToNumeric).
 count=>`var o = {valueOf: fn};\n${['+o;','-o;'].slice(0,count).join('')}`,
 count=>`var o = {[Symbol.toPrimitive]: fn};\n${'~o;'.repeat(count)}`,
];
// A native's callback calls are not counted (that needs the length of the
// Array it iterates): unbounded, so the site is sound but never exact.
const unbounded=[(count:number)=>`[${Array(count).fill('0').join(', ')}].forEach(fn);`];

test('a single activation hides its own later write, and every other run sees it',async()=>{
 for(const write of writes)for(const transport of [...transports,...unbounded])for(const count of [1,2]){
  const source=`let x = "m"; const a = "_f";\nfunction fn() { eval(${write}); }\n${transport(count)}\n`;
  const expected=oracle(source),admitted=await choices(source);
  // Sound: whatever runs is admitted, or the site stays unproven.
  expect({source,sound:admitted===null||expected.every(text=>admitted.includes(text))}).toEqual({source,sound:true});
  // Precise: one invocation is proven, and admits only its one source.
  if(count===1&&transports.includes(transport))expect({source,admitted:admitted?[...admitted].sort():null}).toEqual({source,admitted:expected});
 }
},1_800_000);

test('a function handed down a deep chain of parameters runs once',async()=>{
 const depth=200;
 let chain='';
 for(let level=depth;level>=1;level--)chain+=`function t${level}(f) { ${level===depth?'f();':`t${level+1}(f);`} }\n`;
 const source=`let x = "m"; const a = "_f";\nfunction fn() { eval(x += a); }\n${chain}t1(fn);\n`;
 expect(await choices(source)).toEqual(['m_f']);
},600_000);
