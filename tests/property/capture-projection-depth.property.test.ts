import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A read of a binding whose value is a deep operation tree (`const deep =
 * (s.length) + 1 + 1 ...`) goes through a capture projection, which mirrors
 * the tree one projection rule per level. Those rules run before queued
 * rules, so the projection is complete before a consumer (`deep > 0 ? ...`)
 * reruns over it, instead of re-proving it once per level (quadratic).
 *
 * Generated operator × depth programs are checked against the Node 26
 * reference (every evaluated source is proposed) and a 4096-deep tree is
 * analysed in linear time. */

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

const chains:((depth:number)=>string)[]=[
 depth=>`(s.length)${' + 1'.repeat(depth)}`,
 depth=>`(s.length)${' - 1'.repeat(depth)}`,
 depth=>`(s.length)${' * 1'.repeat(depth)}`,
 depth=>`String(s.length)${' + "x"'.repeat(depth)}`,
 depth=>`(o.v)${' + 1'.repeat(depth)}`,
];
const program=(chain:string)=>`var s="1;";const o={v:2,valueOf(){s="2;";return 3;}};const deep=${chain};eval(deep>0||typeof deep==="string"?s:"3;");eval(String(deep).length>0?"4;":"5;");`;

test('a binding read over a generated operation tree proposes every evaluated source',()=>{
 const sources=chains.flatMap(chain=>[0,1,2,7,64].map(depth=>program(chain(depth))));
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source);
  expect({source,count:choices.length}).toEqual({source,count:2});
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
 }
},300_000);

test('a 4096-deep tree read through a binding is analysed in linear time',()=>{
 const started=performance.now(),choices=proposed(program(chains[0]!(4096))),elapsed=performance.now()-started;
 expect(choices[0]).toEqual(['1;']);
 expect(choices[1]===null||choices[1]!.includes('4;')).toBe(true);
 // One round per level re-proved the tree: 85 s here before (under load).
 expect(elapsed).toBeLessThan(15_000);
},300_000);
