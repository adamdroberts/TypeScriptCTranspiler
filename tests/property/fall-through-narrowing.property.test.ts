import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Control-flow facts the analysis derives from conditions:
 * - `a && b`, `a || b`, `a ?? b` (ES2026 13.13) are a's value when a
 *   selects itself (falsy, truthy, not nullish) and b's otherwise, so b is
 *   the result only when some value of a passes evaluation to it;
 * - a statement after `if (c) S` in a statement list, where S never
 *   completes normally (return, throw, break, continue), runs only when c
 *   was false (true when only the else branch exits), and reads there are
 *   narrowed by that outcome, including `x === undefined` and `x === null`.
 * Programs cross operand values with the operators, and condition chains
 * with argument values; the analysis must admit what node:vm evaluates, and
 * a program with one call proves exactly that one source. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-fall-through-'));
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
const classify='function tag(v) { return (v === null ? "null" : typeof v) + (v ? "T" : "F") + ";"; }\n';

const operands=['0','1','""','"a"','null','undefined','{}','(1 === 1)','(1 === 2)','(1 + 1)'];
test('a logical operator yields its selected operand',async()=>{
 for(const operator of ['&&','||','??'])for(const left of operands)for(const right of ['2','{}','""']){
  const source=`${classify}var v = ${left} ${operator} ${right};\neval(tag(v));\n`;
  expect({source,admitted:await choices(source)}).toEqual({source,admitted:oracle(source)});
 }
},900_000);

const values=['undefined','null','0','"s"','function () {}','{}'];
const chains=[
 'if (x === undefined) return "u;"; if (x === null) return "n;"; return typeof x === "function" ? "f;" : "o;";',
 'if (x !== undefined && x !== null) { if (typeof x === "object") return "o;"; return "p;"; } return "z;";',
 'if ((x !== null && typeof x === "object") || typeof x === "function") return "c;"; if (x == undefined) return "z;"; return "p;";',
 // Only the else branch exits: later statements saw the test true.
 'if (typeof x !== "function") { x = x; } else return "f;"; return x === undefined ? "u;" : "r;";',
];
// Whether a loop or switch completes normally is not proved, so the
// statement after one stays possible: these chains (continue and break past
// an exiting branch) are checked for soundness only.
const loopChains=[
 'for (var i = 0; i < 1; i++) { if (x === 0) continue; return x === 0 ? "bad;" : "ok;"; } return "zero;";',
 'switch (1) { case 1: if (typeof x === "string") break; return "ns;"; } return "s;";',
];
test('a statement after an exiting branch runs only when the branch was not taken',async()=>{
 for(const chain of [...chains,...loopChains]){
  if(chains.includes(chain))for(const value of values){
   // One call: exactly the source it evaluates.
   const source=`function g(x) { ${chain} }\neval(g(${value}));\n`;
   expect({source,admitted:await choices(source)}).toEqual({source,admitted:oracle(source)});
  }
  // Every value through one call site: each source it evaluates is admitted.
  const source=`function g(x) { ${chain} }\nvar xs = [${values.join(', ')}];\nfor (var k = 0; k < xs.length; k++) eval(g(xs[k]));\n`;
  const admitted=await choices(source),expected=oracle(source);
  expect({source,sound:admitted===null||expected.every(text=>admitted.includes(text))}).toEqual({source,sound:true});
 }
},900_000);

test('a long chain of exiting branches narrows each later read',async()=>{
 const depth=300;
 let body='';
 for(let index=0;index<depth;index++)body+=`if (x === ${index}) return "v${index};";\n`;
 const source=`function g(x) {\n${body}return x === undefined ? "u;" : "o;";\n}\neval(g(undefined));\n`;
 expect(await choices(source)).toEqual(['u;']);
},600_000);
