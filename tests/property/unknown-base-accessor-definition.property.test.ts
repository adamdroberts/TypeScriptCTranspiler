import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Object.defineProperty with an accessor descriptor on an object the
 * analysis cannot represent (a value unknown code returned: here an indirect
 * eval of a source it cannot know) runs that
 * object's [[DefineOwnProperty]]: unknown code at the definition (a Proxy
 * trap), whose effects have the definition's execution origins. Its getter
 * and setter escape to that object's holder, which may call them at any
 * later time, so what they write is visible after the definition. Neither
 * is unknown code with no origin: a read that precedes the definition keeps
 * its known values.
 *
 * Generated programs define a getter, a setter or both on such an object,
 * the accessors writing a global, with evaluations of that global before and
 * after the definition (and, in some programs, a read of the accessor
 * property that calls the getter). They are checked against the Node 26
 * reference (every evaluated source is proposed), and every evaluation
 * before the definition proposes exactly the sources known there. */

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

type Accessors='get'|'set'|'both';
/* before known writes and evaluations precede the definition; after
 * evaluations follow it, after an optional read (`o.x`) or write
 * (`o.x = 0`) of the property. The base is what an indirect eval of an
 * unknown source returns (the reference's eval records its argument and
 * returns undefined, so `|| {}` gives Node an object); that eval is the
 * evaluation at index `before`. A function's read (f) is evaluated beside
 * each direct one. */
function program(accessors:Accessors,before:number,after:number,use:'none'|'read'|'write'):string {
 const lines=['var s="0;";function f(){ return s; }'];
 for(let i=0;i<before;i++)lines.push(`s="${i+1};";eval(s);`);
 const get=accessors!=='set'?'get:function(){ s="g;"; return 1; },':'';
 const set=accessors!=='get'?'set:function(v){ s="w;"; },':'';
 lines.push(`var o=(0,eval)("({})"+String(Math.random()).slice(0,0))||{};Object.defineProperty(o,"x",{${get}${set}configurable:true});`);
 if(use==='read')lines.push('o.x;');else if(use==='write')lines.push('o.x=0;');
 for(let i=0;i<after;i++)lines.push('eval(s);eval(f());');
 return lines.join('\n');
}

test('accessors defined on an unrepresented object propose every evaluated source and keep earlier reads exact',()=>{
 const kinds:Accessors[]=['get','set','both'],uses=['none','read','write'] as const;
 const cases=Array.from({length:36},(_,seed)=>{
  const random=rng(seed+7),accessors=kinds[seed%3]!,before=1+Math.floor(random()*3),after=1+Math.floor(random()*2),use=uses[Math.floor(seed/3)%3]!;
  return {before,source:program(accessors,before,after,use)};
 });
 const actuals=evaluated(cases.map(entry=>entry.source));
 for(const [index,{before,source}] of cases.entries()){
  const choices=proposed(source);
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  for(let position=0;position<before;position++)
   expect({source,position,choices:choices[position]}).toEqual({source,position,choices:[`${position+1};`]});
 }
},600_000);
