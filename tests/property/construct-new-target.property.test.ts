import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/** [[Construct]] passes newTarget down a class hierarchy. A SuperCall
 * constructs the base with GetNewTarget() (ES2026 13.3.7.1 steps 4-5), the
 * default derived constructor does the same (15.7.14 step 14.a, 10.2.2),
 * and Reflect.construct(F, args, newTarget) (28.1.2) gives F a newTarget
 * distinct from F. OrdinaryCreateFromConstructor(newTarget, ...) then takes
 * the new object's prototype from newTarget.prototype (10.1.13, 10.1.14),
 * in whichever constructor of the chain allocates it.
 *
 * Generated programs build a chain of classes (each with an explicit
 * constructor calling super(), or none) over a base class or a base
 * function, and construct one member with `new` or with Reflect.construct
 * and some member as newTarget. Every constructor reports new.target's name
 * and the result reports its prototype's tag, through eval. Proposals must
 * equal Node 26's reports exactly. Before this change a base constructor
 * reached through super() saw itself as new.target, and a function
 * constructed with a distinct newTarget took its own prototype. */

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
/** C0 is the base (a class or a function); each Ci extends C(i-1), with an
 * explicit constructor or the default one. Reports are string literals, so
 * evaluating them has no effect. */
function program(depth:number,functionBase:boolean,explicit:readonly boolean[],constructed:number,newTarget:number|null):string {
 const report=(what:string)=>`report('"'+${what}+'";');`;
 const lines=['function report(s){eval(s);}'];
 lines.push(functionBase?`function C0(){${report('"C0:"+new.target.name')}}`:`class C0{constructor(){${report('"C0:"+new.target.name')}}}`);
 for(let index=1;index<depth;index++)
  lines.push(explicit[index]?`class C${index} extends C${index-1}{constructor(){super();${report(`"C${index}:"+new.target.name`)}}}`:`class C${index} extends C${index-1}{}`);
 for(let index=0;index<depth;index++)lines.push(`C${index}.prototype.tag="t${index}";`);
 lines.push(newTarget===null?`var o=new C${constructed}();`:`var o=Reflect.construct(C${constructed},[],C${newTarget});`);
 lines.push(report('"tag:"+o.tag'));
 return lines.join('\n');
}

test('new.target and the allocated prototype follow newTarget through super() and Reflect.construct',()=>{
 const random=generator(0x5eed01),cases:string[]=[];
 for(let index=0;index<40;index++){
  const depth=1+random(4),explicit=Array.from({length:depth},()=>random(2)===1);
  const constructed=random(depth);
  // Reflect.construct's newTarget is some member at or below the one
  // constructed, so derived constructors still reach their base.
  const newTarget=random(2)?null:constructed+random(depth-constructed);
  cases.push(program(depth,random(3)===0,explicit,constructed,newTarget));
 }
 // One deep chain of explicit constructors.
 cases.push(program(24,false,Array.from({length:24},()=>true),23,null));
 const actuals=evaluated(cases);
 for(const [index,source] of cases.entries()){
  const calls=proposed(source),found=calls.length?calls[0]!:[];
  expect({source,found:found&&[...new Set(found)].sort()}).toEqual({source,found:[...new Set(actuals[index]!.map(String))].sort()});
 }
});
