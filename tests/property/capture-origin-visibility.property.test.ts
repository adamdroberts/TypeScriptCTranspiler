import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations,setSourceAnalysisWarningWriter} from '../../src/source-value-flow';

/* A capture view filters what it reads by its phases: each phase's read
 * context hides later known writes and effects that are not yet visible, and
 * an activation-only phase keeps a read in one closure called from several
 * functions to the call it was made under. Unknown effects (an opaque call's
 * origins, conditioned on a parameter) reach the views through origin edges
 * and must not make them drop an evaluated source.
 *
 * Generated programs, where k closures read a global from p runner
 * functions with writes and opaque calls (an unknown callee passed to a
 * function with a parameter) between them, are checked against the Node 26
 * reference (every evaluated source is proposed) and for the phase filter (a
 * run's reads never propose a known write that comes after the run). A
 * program with 96 runners over 24 closures is analysed within a fixed cell
 * budget. Sharing capture regions across activation-only phases fails the
 * phase-filter check (a run's read proposes a later write). */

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
function rng(seed:number):()=>number {let s=seed>>>0||1;return ()=>{s^=s<<13;s>>>=0;s^=s>>>17;s^=s<<5;s>>>=0;return s/4294967296;};}

/* steps[t] before run t (t < p), or after every run (t = p): "write" writes
 * `${t+1};` to the global, "opaque" calls poke with a callee read under a
 * key the analysis cannot resolve (at run time a function that does
 * nothing), "none" does neither. Runner i calls closure i % k from inside a
 * helper with a parameter, so each read is a capture of the closure's
 * activation under the runner's call. */
type Step='write'|'opaque'|'none';
function program(k:number,p:number,steps:readonly Step[]):string {
 const head=`var s="0;";var keys=["noop","no"+"op"];globalThis.noop=function(){};
function poke(f){ f(); }
function via(g,x){ return g(x); }`;
 const readers=Array.from({length:k},(_,j)=>`function r${j}(x){ return s; }`).join('\n');
 const runs=Array.from({length:p},(_,i)=>`function run${i}(){ return via(r${i%k},${i}); }`).join('\n');
 const step=(t:number):string=>steps[t]==='write'?`s="${t+1};";`:steps[t]==='opaque'?`poke(globalThis[keys[${t}%2]]);`:'';
 const body=Array.from({length:p},(_,i)=>`${step(i)}var out${i}=run${i}();`).join('\n');
 const evals=Array.from({length:p},(_,i)=>`eval(out${i});`).join('');
 return `${head}\n${readers}\n${runs}\n${body}\n${step(p)}\n${evals}eval(s);`;
}

test('captured reads across runners and opaque calls propose every evaluated source and no later known write',()=>{
 const kinds:Step[]=['write','opaque','none'];
 const cases=Array.from({length:48},(_,seed)=>{
  const random=rng(seed+101),k=1+Math.floor(random()*3),p=1+Math.floor(random()*4);
  const steps=Array.from({length:p+1},()=>kinds[Math.floor(random()*kinds.length)]!);
  return {p,steps,source:program(k,p,steps)};
 });
 const actuals=evaluated(cases.map(entry=>entry.source));
 for(const [index,{p,steps,source}] of cases.entries()){
  const choices=proposed(source);
  expect({source,count:choices.length}).toEqual({source,count:p+1});
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  for(let run=0;run<p;run++)for(let later=run+1;later<=p;later++)if(steps[later]==='write')
   expect({source,run,later,proposed:!!choices[run]?.includes(`${later+1};`)}).toEqual({source,run,later,proposed:false});
 }
},600_000);

test('96 runners over 24 closures with opaque calls between them are analysed within a fixed cell budget',()=>{
 const p=96,steps=Array.from({length:p+1},(_,t):Step=>t%3===0?'opaque':t%3===1?'write':'none');
 const source=program(24,p,steps);
 const previous=process.env.TSC2C_SOURCE_ANALYSIS_CELLS,warnings:string[]=[];
 process.env.TSC2C_SOURCE_ANALYSIS_CELLS='400000';setSourceAnalysisWarningWriter(text=>warnings.push(text));
 try{
  const choices=proposed(source);
  expect(warnings).toEqual([]);
  expect(choices.length).toBe(p+1);
 }finally{setSourceAnalysisWarningWriter(undefined);if(previous===undefined)delete process.env.TSC2C_SOURCE_ANALYSIS_CELLS;else process.env.TSC2C_SOURCE_ANALYSIS_CELLS=previous;}
},600_000);
