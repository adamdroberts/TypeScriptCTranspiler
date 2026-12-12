import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* An ordered conversion List (an operator's operands, a template's
 * substitutions, a call's converted arguments) runs each later conversion
 * only after every earlier one completes normally (ES2026 13.15.3, 13.2.8.6).
 * A primitive whose conversion completes normally runs no code, so its place
 * in the List is unobservable: it reaches its conversion without waiting for
 * the earlier ones. So does an operator's result (always a primitive) under
 * ToPrimitive. Objects (whose valueOf/toString may run) and primitives
 * whose conversion throws (a Symbol under ToNumber or ToString, a BigInt
 * under ToNumber) still wait, and an abrupt earlier conversion still
 * suppresses their effects.
 *
 * Each generated program also runs here with eval captured: the analysis
 * must propose every source the program actually evaluates. A chain nested
 * one operator per level settles in one solver pass, so a 4096-deep chain
 * over an awaited operand is analysed in linear time. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
/** The sources each program's eval calls evaluate, run by the ES2026
 * reference engine (one process for every program). */
function evaluated(sources:readonly string[]):unknown[][] {
 const driver='const sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];new Function("eval",source)(value=>{seen.push(value);});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}

/* Operands: primitives whose conversions complete or throw, and objects whose
 * conversion records its order. */
const operands=['1','"a"','true','null','undefined','1n','Symbol()','o','p','t','-o','~p','+t','typeof o'];
const operators=['+','-','*','<','==','&'];
const forms=[
 (a:string,b:string,c:string,op:string)=>`(${a} ${op} ${b}) ${op} ${c}`,
 (a:string,b:string,c:string,op:string)=>`${a} ${op} (${b} ${op} ${c})`,
 (a:string,b:string,c:string)=>`\`\${${a}}-\${${b}}-\${${c}}\``,
 (a:string,b:string,c:string)=>`String.fromCodePoint(${a},${b},${c})`,
 (a:string,b:string,c:string)=>`Math.max(${a},${b},${c})`,
];
const prelude='var s="";const o={valueOf(){s+="o";return 1;},toString(){s+="O";return "x";}},p={valueOf(){s+="p";return 2;},toString(){s+="P";return "y";}},t={valueOf(){s+="t";throw 0;},toString(){s+="T";throw 0;}};';

test('converted operands run in order and only after normal predecessors',()=>{
 let index=0;const sources:string[]=[];
 for(const form of forms)for(const op of operators){
  if(index++%2&&form.length<4)continue;
  for(let a=0;a<operands.length;a++)for(let b=0;b<operands.length;b+=3)for(let c=1;c<operands.length;c+=4){
   const expression=form(operands[a]!,operands[b]!,operands[c]!,op);
   sources.push(`${prelude}try{${expression};}catch(e){s+="!";}eval(s+";");`);
  }
 }
 const actuals=evaluated(sources);
 for(const [position,source] of sources.entries()){
   const actual=actuals[position]!,choices=proposed(source);
   expect({source,sound:choices.length===1&&(choices[0]===null||actual.every(value=>typeof value!=='string'||choices[0]!.includes(value)))}).toEqual({source,sound:true});
 }
},300_000);

test('a chain of effect-free primitives keeps one exact text',()=>{
 for(const op of ['+','-','*']){
  const source=`eval(String(${Array.from({length:32},(_,index)=>String(index%5+1)).join(` ${op} `)})+";");`;
  expect(proposed(source)).toEqual([[String(evaluated([source])[0]![0])]]);
 }
});

test('a 4096-deep chain over an awaited operand settles in one pass',()=>{
 const source=`var src="";async function f(){const deep=(await Promise.resolve(11))${' + 1'.repeat(4096)};eval(deep===4107?"1;":"2;");}f();`;
 const started=performance.now(),choices=proposed(source),elapsed=performance.now()-started;
 expect(choices.length).toBe(1);
 expect(choices[0]===null||choices[0]!.includes('1;')).toBe(true);
 // The quadratic predecessor took minutes here; linear time is seconds.
 expect(elapsed).toBeLessThan(60_000);
},300_000);

test('early primitives never open the later conversions of an abrupt List',()=>{
 const separators=['','-','${1}','${"a"}${2n}','${null}${true}'];
 const objects='class C {}var first={toString(){throw 0;},valueOf(){throw 0;}},second={toString(){C.toString=external;return "x";},valueOf(){C.toString=external;return 1;}};';
 for(const separator of separators)for(const repeat of [1,3]){
  const middle=separator.repeat(repeat),numbers='1,'.repeat(repeat);
  for(const expression of [`\`\${first}${middle}\${second}\``,`String.fromCodePoint(65,${numbers}first,${numbers}second)`,`Math.max(${numbers}first,${numbers}second)`]){
   const source=`${objects}try{${expression};}catch(error){}eval(C.toString());`;
   expect({source,choices:proposed(source).at(-1)}).toEqual({source,choices:['class C {}']});
  }
 }
},300_000);
