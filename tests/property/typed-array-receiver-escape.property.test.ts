import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A %TypedArray%.prototype method validates its receiver (ValidateTypedArray,
 * ES2026 23.2.4.4) and reads and writes its elements through the TypedArray
 * exotic object's internal methods (10.4.5): no property of the receiver or
 * of its prototype chain is read, so no getter, setter or method reachable
 * from the receiver runs. Only TypedArraySpeciesCreate (map, filter, slice,
 * subarray) reads the receiver's "constructor", and toLocaleString invokes
 * each element's toLocaleString. A receiver that is no TypedArray (an
 * ordinary object, a function, a Proxy) is rejected before any such read.
 *
 * Generated programs define accessors at an index and at a named key on the
 * TypedArray's prototype whose getters and setters throw an error object
 * with a program toString, call a method or getter with the TypedArray or
 * another value as receiver, and evaluate a source that only unknown code
 * could change. They are checked against the Node 26 reference, and the
 * evaluation proposes exactly that source. Members that do run receiver
 * code keep running it: a getter writing the evaluated source is proposed. */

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

// Members whose algorithm reads no property reachable from the receiver.
const QUIET=['get buffer','get byteLength','get byteOffset','get length','at(0)','includes(0)','indexOf(0)','lastIndexOf(0)','fill(1)','copyWithin(0,0)',
 'reverse()','set([1])','toReversed()','with(0,1)','join()','keys()','values()','entries()','sort()','toSorted()','forEach(function(){})','some(function(){return false;})'] as const;
type Receiver='typed'|'object'|'proxy';
function program(member:string,key:'index'|'named',receiver:Receiver):string {
 const lines=['var s="a;";','function E(m){this.message=m;}','E.prototype.toString=function(){return "E: "+this.message;};'];
 const at=key==='index'?'0':'"tag"';
 lines.push(`Object.defineProperty(Int8Array.prototype,${at},{get:function(){throw new E("g");},set:function(v){throw new E("s");},configurable:true});`);
 lines.push(receiver==='typed'?'var r=new Int8Array([0,0]);':receiver==='object'?'var r={length:1};':'var r=new Proxy({},{get:function(){ s="p;"; }});');
 const call=member.startsWith('get ')?`Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Int8Array.prototype),"${member.slice(4)}").get.call(r)`:
  `Object.getPrototypeOf(Int8Array.prototype).${member.slice(0,member.indexOf('('))}.call(r${member.endsWith('()')?'':','+member.slice(member.indexOf('(')+1,-1)})`;
 lines.push(`try{ var x=${call}; }catch(e){}`);
 lines.push('eval(s);');
 return lines.join('\n');
}

test('TypedArray prototype members run no code reachable from their receiver',()=>{
 const sources:string[]=[];
 for(const member of QUIET)for(const key of ['index','named'] as const)for(const receiver of ['typed','object','proxy'] as const)sources.push(program(member,key,receiver));
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source);
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  expect({source,choices}).toEqual({source,choices:[['a;']]});
 }
},600_000);

test('species members still read the receiver constructor',()=>{
 const sources=['map(function(v){return v;})','filter(function(){return true;})','slice(0)','subarray(0)'].map(member=>[
  'var s="a;";','var r=new Int8Array([1,2]);',
  'Object.defineProperty(r,"constructor",{get:function(){ s="c;"; return Int8Array; }});',
  `var x=r.${member};`,'eval(s);'].join('\n'));
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source);
  expect({source,actual:actuals[index],covered:(actuals[index] as string[]).every(value=>choices[0]===null||choices[0]!.includes(value))}).toEqual({source,actual:['c;'],covered:true});
 }
},600_000);
