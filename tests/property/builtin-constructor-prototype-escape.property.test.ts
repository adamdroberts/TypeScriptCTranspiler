import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A native that reads or converts a value it is given (an element concat
 * copies, an argument it compares, joins, serializes or copies) reaches
 * that value's own members and its prototype chain, never the object a
 * constructor's "prototype" property holds: only a construction
 * (GetPrototypeFromConstructor) or OrdinaryHasInstance reads it, and both
 * are calls of the constructor itself. A built-in constructor's "prototype"
 * is a non-writable, non-configurable data property (ES2026 23.2.6.2 and
 * every other constructor's prototype property), so reading it runs nothing.
 * Accessors a program defines on Int8Array.prototype therefore run only
 * when a TypedArray's element or property is accessed.
 *
 * Generated programs define accessors on a constructor's prototype (at an
 * index or a named key) whose getter and setter write the evaluated source,
 * hand the constructor to a native that reads it, and evaluate the source.
 * They are checked against the Node 26 reference and must propose exactly
 * the source Node evaluates. A program that does read through the prototype
 * object (an instance's element) keeps the accessor's write. */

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

// Array.prototype is also the array literals' own prototype, and an
// Error.prototype is that of the exceptions natives throw: both are reached
// through those objects, so they are not part of this partition.
const CONSTRUCTORS=['Int8Array','Float64Array','Uint8Array','Map','Promise'] as const;
const READS=[
 (C:string)=>`var r=[${C}].concat([${C}]);`,
 (C:string)=>`var r=[${C},1].slice(0);`,
 (C:string)=>`var r=[${C}].includes(${C});`,
 (C:string)=>`var r=[${C}].indexOf(${C});`,
 (C:string)=>`var r=Array.from([${C}]);`,
 (C:string)=>`var r=JSON.stringify({a:${C}});`,
 (C:string)=>`var r=Object.keys(${C});`,
] as const;
function program(C:string,key:'index'|'named',read:(C:string)=>string,instance:boolean):string {
 const at=key==='index'?'0':'"tag"';
 return ['var s="a;";',
  `Object.defineProperty(${C}.prototype,${at},{get:function(){ s="g;"; return 1; },set:function(v){ s="s;"; },configurable:true});`,
  read(C),
  instance?`try{ var x=new ${C}(1)[${at}]; }catch(e){}`:'',
  'eval(s);'].join('\n');
}

test('natives reading a built-in constructor do not run accessors on its prototype object',()=>{
 const sources:string[]=[];
 for(const C of CONSTRUCTORS)for(const key of ['index','named'] as const)for(const read of READS)sources.push(program(C,key,read,false));
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source);
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  expect({source,choices}).toEqual({source,choices:[['a;']]});
 }
},600_000);

test('a read through the prototype object still runs its accessor',()=>{
 const sources:string[]=[];
 for(const C of CONSTRUCTORS)for(const key of ['index','named'] as const)sources.push(program(C,key,READS[0],true));
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source);
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
 }
},600_000);
