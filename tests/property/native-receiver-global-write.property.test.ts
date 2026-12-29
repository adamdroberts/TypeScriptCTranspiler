import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A program function that a native calls through its escape (a comparator,
 * a callback the analysis does not model per call) receives native values:
 * its this value may be any object that reached a native, the global object
 * included (a sloppy function called with undefined). A store
 * `this.key = value` there writes the program's own value. When the base is
 * a native value it may be the global object, so the global binding `key`
 * may now hold that value, but no unknown code runs: a native value's
 * setter is intrinsic or a program accessor that escaped. The binding must
 * therefore keep a finite set of values, not become unknown.
 *
 * Generated programs store a string through the escaped callback's this
 * value under a global's name (strict or sloppy, data value or computed
 * concatenation of known strings) and evaluate that global. They are checked
 * against the Node 26 reference (every evaluated source is proposed) and
 * every evaluation must propose a finite set. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):unknown[][] {
 const driver='const sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];(0,eval)("var message, t;");new Function("eval",source)(value=>{seen.push(value);});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}

function program(key:'message'|'t',strict:boolean,value:'literal'|'concat'):string {
 const stored=value==='literal'?'"k;"':'"k"+";"';
 return [`var ${key}="a;";`,
  `try{ [2,1].sort(function(a,b){ ${strict?'"use strict"; ':''}this.${key}=${stored}; return 0; }); }catch(e){}`,
  `eval(${key});`].join('\n');
}

test('a store through an escaped callback receiver keeps the global binding finite',()=>{
 const sources:string[]=[];
 for(const key of ['message','t'] as const)for(const strict of [false,true])for(const value of ['literal','concat'] as const)sources.push(program(key,strict,value));
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source);
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  expect({source,finite:choices.every(choice=>choice!==null)}).toEqual({source,finite:true});
 }
},600_000);
