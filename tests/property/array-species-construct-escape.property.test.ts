import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Array.prototype.slice and concat create their result with
 * ArraySpeciesCreate (ES2026 10.4.2.3): Get(O, "constructor"), then
 * Get(C, @@species), then Construct(C, « length »). The analysis models
 * those steps; the native's escape of its receiver therefore does not also
 * reach the receiver's "constructor" value, whose @@species the escape
 * would otherwise call and construct with unknown arguments and an unknown
 * this value (a write through that this value reaches every object).
 *
 * Generated programs give an Array a program species constructor (a
 * function or a class, its @@species a data property or a getter, the
 * "constructor" a data property or a getter that writes a global), call
 * slice or concat, and evaluate a property the species constructor stores
 * on the result and the global the getters write. They are checked against
 * the Node 26 reference (every evaluated source is proposed), and the
 * stored property's evaluation proposes exactly the source stored. */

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

type Shape={kind:'function'|'class';species:'data'|'getter';holder:'data'|'getter';method:'slice'|'concat'};
function program({kind,species,holder,method}:Shape):string {
 const lines=['var s="0;";'];
 lines.push(kind==='function'?'function C(n){ this.t="k;"; }':'class C { constructor(n){ this.t="k;"; } }');
 lines.push(species==='data'?'var h={};h[Symbol.species]=C;':'var h={get [Symbol.species](){ s="p;"; return C; }};');
 lines.push(holder==='data'?'var a=[1,2];a.constructor=h;':'var a=[1,2];Object.defineProperty(a,"constructor",{get:function(){ s="c;"; return h; }});');
 lines.push(method==='slice'?'var r=a.slice(0);':'var r=a.concat([3]);');
 lines.push('eval(r.t);eval(s);');
 return lines.join('\n');
}

test('slice and concat construct a program species once, with no unknown construction',()=>{
 const shapes:Shape[]=[];
 for(const kind of ['function','class'] as const)for(const species of ['data','getter'] as const)for(const holder of ['data','getter'] as const)for(const method of ['slice','concat'] as const)shapes.push({kind,species,holder,method});
 const sources=shapes.map(program),actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source);
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  expect({source,stored:choices[0]}).toEqual({source,stored:['k;']});
 }
},600_000);
