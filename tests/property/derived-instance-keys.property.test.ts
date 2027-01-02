import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/** A derived class's instance is created by its base's [[Construct]]
 * (ES2026 10.2.2 step 5.a): when every base of the chain is a program class
 * or function, that is OrdinaryCreateFromConstructor (10.1.13), an ordinary
 * object whose [[OwnPropertyKeys]] is OrdinaryOwnPropertyKeys (10.1.11).
 * Object.keys, Reflect.ownKeys and for-in then list exactly the properties
 * the constructors define.
 *
 * Generated programs build a chain of classes over a class or a function
 * base, with explicit constructors (calling super()) or default ones, each
 * defining its own field, and list the instance's keys with one of the
 * three operations, reporting each key through eval. The proposals must
 * include Node 26's reports, and over program constructors they must equal
 * the proposals for an object literal with the same fields listed the same
 * way: the derived instance is as precise as any ordinary object (whose
 * listing the analysis still widens by an absent element and, for
 * Reflect.ownKeys, a Symbol). A chain over a builtin base (Array, Map,
 * Error) keeps its exotic or native keys uncertain. Before this change a
 * derived instance's "opaque" derived-class mark made its keys unknown. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):unknown[][] {
 const driver='const vm=require("vm");const sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source,{eval:value=>{seen.push(value);}});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}
/** A small deterministic generator (mulberry32). */
function generator(seed:number):(bound:number)=>number {
 let state=seed>>>0;
 return bound=>{state=(state+0x6d2b79f5)>>>0;let t=state;t=Math.imul(t^(t>>>15),t|1);t^=t+Math.imul(t^(t>>>7),t|61);return (((t^(t>>>14))>>>0)%bound);};
}
type Base='class'|'function'|'Array'|'Map'|'Error';
const LISTINGS=['for(var k of Object.keys(o))report(k);','for(var k of Reflect.ownKeys(o))report(typeof k==="string"?k:"symbol");','for(var k in o)report(k);'] as const;
/** C1..Cn extend C0 (or a builtin); an explicit constructor defines its
 * field after super(), a default one defines none. Each key is reported as
 * a string literal, so evaluating it has no effect. */
function program(base:Base,explicit:readonly boolean[],listing:number,literal=false):string {
 const lines=['function report(k){eval(\'"\'+k+\'"\');}'];
 if(base==='class')lines.push('class C0{constructor(){this.f0=0;}}');
 else if(base==='function')lines.push('function C0(){this.f0=0;}');
 else lines.push(`var C0=${base};`);
 for(let index=1;index<explicit.length;index++)
  lines.push(explicit[index]?`class C${index} extends C${index-1}{constructor(){super();this.f${index}=${index};}}`:`class C${index} extends C${index-1}{}`);
 // The reference: an object literal with the fields the chain defines.
 const fields=[...base==='class'||base==='function'?['f0:0']:[],...explicit.flatMap((own,index)=>index>0&&own?[`f${index}:${index}`]:[])];
 lines.push(literal?`var o={${fields.join(',')}};`:`var o=new C${explicit.length-1}();`,LISTINGS[listing]!);
 return lines.join('\n');
}

test('a derived instance over program constructors lists exactly the keys its constructors define',()=>{
 const random=generator(0xd3c1a55),cases:{source:string;exact:boolean;reference:string}[]=[];
 const bases:readonly Base[]=['class','function','class','function','Array','Map','Error'];
 for(let index=0;index<42;index++){
  const base=bases[random(bases.length)]!,depth=2+random(4);
  const explicit=Array.from({length:depth},()=>random(2)===1),listing=random(LISTINGS.length);
  cases.push({source:program(base,explicit,listing),reference:program(base,explicit,listing,true),exact:base==='class'||base==='function'});
 }
 // One deep chain of explicit constructors.
 const deep=Array.from({length:20},()=>true);
 cases.push({source:program('class',deep,0),reference:program('class',deep,0,true),exact:true});
 const actuals=evaluated(cases.map(item=>item.source));
 for(const [index,{source,exact,reference}] of cases.entries()){
  const calls=proposed(source),found=calls.length?calls[0]!:[],expected=[...new Set(actuals[index]!.map(String))].sort();
  expect({source,missing:found===null?[]:expected.filter(key=>!found.includes(key))}).toEqual({source,missing:[]});
  if(exact){const references=proposed(reference),listed=references.length?references[0]!:[];
   expect({source,found:found&&[...new Set(found)].sort()}).toEqual({source,found:listed&&[...new Set(listed)].sort()});}
 }
});
