import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A for-in key is one of the enumerable String keys of the object or of an
 * object on its prototype chain (EnumerateObjectProperties, ES2026
 * 14.7.5.9), each listed as Object.keys lists that object's. Built-in
 * properties are non-enumerable (clause 18), so %Object.prototype% and
 * %Array.prototype% add only what the program defines on them enumerably. A
 * key that may have been deleted, or whose enumerability is not decided, is
 * still listed (a sound superset), and an undefined or null expression
 * enumerates nothing. A function or class enumerates only its program-defined
 * enumerable keys (its static fields, not its methods or accessors), and
 * %Function.prototype% only what the program defines on it.
 *
 * Generated objects (literals, arrays, strings, Object.create chains up to
 * four deep, non-enumerable properties from Object.defineProperty, writes to
 * Object.prototype, deletes) are checked against the Node 26 reference: every
 * enumerated key is proposed, and without deletes or shadowing exactly the
 * enumerated keys are. A 256-deep prototype chain is analysed in bounded
 * time and stays exact. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):unknown[][] {
 // Each program runs in its own realm: one that writes Object.prototype
 // must not reach the next.
 const driver='const vm=require("vm"),sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source,{eval:value=>{seen.push(value);}});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}
function rng(seed:number):()=>number {let s=seed>>>0||1;return ()=>{s^=s<<13;s>>>=0;s^=s>>>17;s^=s<<5;s>>>=0;return s/4294967296;};}

// Each program enumerates one value with for-in and evaluates every key.
// `exact`: no delete and no non-enumerable property shadowing an inherited
// enumerable one, so the enumerated keys are all the analysis may propose.
function program(random:()=>number):{source:string;exact:boolean} {
 const pick=<T,>(items:readonly T[]):T=>items[Math.floor(random()*items.length)]!;
 const names=['a','b','c','d','e'],lines:string[]=[];let exact=true;
 const kind=pick(['literal','array','string','chain','null']);
 if(random()<0.3){lines.push(`Object.prototype.${pick(names)}p=1;`);}
 if(kind==='literal')lines.push(`var o={${names.filter(()=>random()<0.6).map(key=>`${key}:1`).join(',')}};`);
 else if(kind==='array')lines.push(`var o=[${Array.from({length:Math.floor(random()*4)},(_,index)=>index).join(',')}];`);
 else if(kind==='string')lines.push(`var o="${'xyz'.slice(0,Math.floor(random()*4))}";`);
 else if(kind==='null')lines.push(`var o=${pick(['null','undefined'])};`);
 else {
  const depth=1+Math.floor(random()*4),defined=new Set<string>();
  lines.push('var p0={};');
  for(let level=1;level<=depth;level++)lines.push(`var p${level}=Object.create(p${level-1});`);
  for(let level=0;level<=depth;level++)for(const key of names)if(random()<0.3){
   if(random()<0.3){lines.push(`Object.defineProperty(p${level},"${key}",{value:1,enumerable:false});`);if(defined.has(key))exact=false;}
   else lines.push(`p${level}.${key}=1;`);
   defined.add(key);
  }
  lines.push(`var o=p${depth};`);
 }
 if(kind!=='string'&&kind!=='null'&&random()<0.25){lines.push(`delete o.${pick(names)};`);exact=false;}
 lines.push('for(var k in o)eval(k);');
 return {source:lines.join('\n'),exact};
}

test('for-in keys are the enumerable keys along the prototype chain',()=>{
 const cases=Array.from({length:120},(_,seed)=>program(rng(seed+1)));
 const actuals=evaluated(cases.map(entry=>entry.source));
 for(const [index,{source,exact}] of cases.entries()){
  const choices=proposed(source),seen=[...new Set(actuals[index]!.filter((value):value is string=>typeof value==='string'))].sort();
  expect({source,count:choices.length}).toEqual({source,count:1});
  const listed=choices[0]===null?null:[...choices[0]!].sort();
  expect({source,sound:listed===null||seen.every(key=>listed.includes(key))}).toEqual({source,sound:true});
  if(exact)expect({source,listed}).toEqual({source,listed:seen});
 }
},600_000);

// Functions and classes: a function's own keys are its program-defined
// properties (length, name and prototype are non-enumerable), %Function.prototype%
// adds only what the program defines on it, and a class's methods, accessors
// and static methods are non-enumerable while its static fields are
// enumerable (ES2026 10.2.5, 10.2.8, 15.7.14).
function callableProgram(random:()=>number):string {
 const pick=<T,>(items:readonly T[]):T=>items[Math.floor(random()*items.length)]!;
 const lines:string[]=[];
 if(random()<0.3)lines.push(`Function.prototype.${pick(['fa','fb'])}=1;`);
 const kind=pick(['declaration','expression','generator','arrow','class','native']);
 if(kind==='declaration')lines.push('function o(){}');
 else if(kind==='expression')lines.push('var o=function(){};');
 else if(kind==='generator')lines.push('var o=function*(){};');
 else if(kind==='arrow')lines.push('var o=()=>1;');
 else if(kind==='native')lines.push(`var o=${pick(['Object.keys','Math.max','Array.prototype.map'])};`);
 else {
  const members=[pick(['m(){}','get g(){return 1}','set g(v){}']),pick(['static s=1;','static t(){}','static get u(){return 1}','']),pick(['n(){}',''])];
  lines.push(`class o{${members.join(' ')}}`);
  if(random()<0.5)lines.push('for(var q in o.prototype)eval(q);');
 }
 if(kind!=='native'&&random()<0.5)lines.push(`o.${pick(['a','b'])}=1;`);
 lines.push('for(var k in o)eval(k);');
 return lines.join('\n');
}

test('for-in over functions and classes lists their enumerable keys exactly',()=>{
 const sources=Array.from({length:120},(_,seed)=>callableProgram(rng((seed+1)*2654435761)));
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source),seen=[...new Set(actuals[index]!.filter((value):value is string=>typeof value==='string'))].sort();
  const listed=[...new Set(choices.flatMap(choice=>choice===null?['<unknown>']:[...choice]))].sort();
  expect({source,listed}).toEqual({source,listed:seen});
 }
},600_000);

test('a 256-deep prototype chain is enumerated exactly in bounded time',()=>{
 const depth=256,lines=['var p0={k0:1};'];
 for(let level=1;level<=depth;level++)lines.push(`var p${level}=Object.create(p${level-1});p${level}.k${level}=1;`);
 lines.push(`for(var k in p${depth})eval(k);`);
 const started=performance.now(),choices=proposed(lines.join('\n')),elapsed=performance.now()-started;
 expect(choices.length).toBe(1);
 expect([...choices[0]!].sort()).toEqual(Array.from({length:depth+1},(_,level)=>`k${level}`).sort());
 expect(elapsed).toBeLessThan(60_000);
},300_000);
