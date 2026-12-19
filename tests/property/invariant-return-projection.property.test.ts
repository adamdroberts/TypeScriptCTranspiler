import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A return projection substitutes one call's actuals into the callee's
 * return graph. Mutually recursive functions nest those projections along
 * every call path; a constant operand (`-1`, a literal, a conversion of one)
 * cannot depend on any actual, so every projection keeps it as it is instead
 * of copying it once per path (exponential in the functions involved: four
 * functions ran past two minutes before).
 *
 * Generated cycles of n functions, each calling the others under ||, &&
 * or ?? with permuted arguments and returning constant operations, are
 * checked against the Node 26 reference (every evaluated source is proposed),
 * and a 24-function cycle is analysed in bounded time. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):unknown[][] {
 const driver='const sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];new Function("eval",source)(value=>{seen.push(value);});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}

const constants=['-1','NE','1 + 1','"x" + 1','!0','~0'];
// Each function stops when its arguments meet (depth bounds the recursion at
// run time) and otherwise combines the other functions' results.
function program(n:number,operator:string,constant:string):string {
 const fns=Array.from({length:n},(_,i)=>{
  const calls=Array.from({length:n},(_,j)=>j).filter(j=>j!==i).map(j=>`f${j}(${j%2?'b,a':'a,b'},d-1)`);
  return `function f${i}(a,b,d){ if(d<=0||a===b)return ${constant}; return ${calls.join(` ${operator} `)} ${operator} ${constant}; }`;
 }).join('\n');
 return `var NE=-1;\n${fns}\nvar r=f0("x","y",2);eval(r===-1?"1;":r===2?"2;":"3;");eval(typeof r==="string"?"4;":"5;");`;
}

test('a cycle of mutually recursive functions proposes every evaluated source',()=>{
 const sources=[2,3,4].flatMap(n=>['||','&&','??'].flatMap(operator=>constants.map(constant=>program(n,operator,constant))));
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source);
  expect({source,count:choices.length}).toEqual({source,count:2});
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
 }
},600_000);

test('a 24-function recursive cycle is analysed in bounded time',()=>{
 const started=performance.now(),choices=proposed(program(24,'||','NE')),elapsed=performance.now()-started;
 expect(choices[0]===null||choices[0]!.includes('1;')).toBe(true);
 // Four functions ran past two minutes before.
 expect(elapsed).toBeLessThan(60_000);
},300_000);
