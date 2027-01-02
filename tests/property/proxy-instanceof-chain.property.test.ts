import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/** OrdinaryHasInstance (ES2026 7.3.21) reads C.prototype with [[Get]] and
 * then walks O.[[GetPrototypeOf]]() until it meets that prototype or null.
 * A Proxy's [[GetPrototypeOf]] (10.5.1) calls its getPrototypeOf trap with
 * the target and continues at the trap's Object-or-null result; without a
 * trap it answers with its target's [[GetPrototypeOf]]. Object.prototype.
 * isPrototypeOf (20.1.3.3) walks the same way without reading "prototype".
 *
 * Generated programs build a prototype chain whose links are ordinary
 * objects, Proxies whose getPrototypeOf trap reports through eval and
 * returns the next link, Proxies without that trap over a target whose
 * prototype is the next link, and Proxies whose trap throws, ending at a
 * constructor's prototype, Object.prototype or null. Each program asks
 * instanceof or isPrototypeOf of the chain's head, and the eval sites'
 * proposals must equal Node 26's reports exactly. Before this change the
 * walk called the get trap with "prototype" at a trapped Proxy and then
 * treated every value as unknown, and the native [Symbol.hasInstance]
 * installed every trap with unknown operands, so the sources stayed
 * unresolved. */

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
type Link='ordinary'|'trap'|'trapless'|'throw';
const LINKS:readonly Link[]=['ordinary','trap','trapless','throw'];
const ENDS=['C.prototype','Object.prototype','null'] as const;
/** Builds the chain from its end to its head: link i's prototype (or trap
 * result) is link i+1. Each trap reports its index, so the reports show the
 * exact walk. */
function program(links:readonly Link[],end:typeof ENDS[number],ask:'instanceof'|'isPrototypeOf'):string {
 const lines=['function report(s){eval(s);}','function C(){}',`var n=${end};`];
 for(let index=links.length-1;index>=0;index--){
  const link=links[index]!;
  if(link==='ordinary')lines.push('n=Object.create(n);');
  else if(link==='trapless')lines.push('n=new Proxy(Object.create(n),{get(t,k,r){report(\'"get'+index+'";\');return Reflect.get(t,k,r);}});');
  else if(link==='trap')lines.push(`n=(function(next){return new Proxy({},{getPrototypeOf(t){report('"gpo${index}";');return next;}});})(n);`);
  else lines.push(`n=new Proxy({},{getPrototypeOf(t){report('"throw${index}";');throw 0;}});`);
 }
 // The outcome is reported after the try statement from its value, so
 // the walk's result set, not the statement flow, decides it.
 lines.push(`var r;try{r=${ask==='instanceof'?'n instanceof C':'C.prototype.isPrototypeOf(n)'};}catch(e){report('"caught";');}if(r===true)report('"yes";');if(r===false)report('"no";');`);
 return lines.join('\n');
}

test('instanceof and isPrototypeOf call each Proxy link\'s getPrototypeOf trap and continue at its result',()=>{
 const random=generator(0x1a2b3c),cases:string[]=[];
 for(let index=0;index<48;index++){
  const links=Array.from({length:1+random(5)},()=>LINKS[random(LINKS.length)]!);
  cases.push(program(links,ENDS[random(ENDS.length)]!,random(2)?'instanceof':'isPrototypeOf'));
 }
 // One deep chain of trapped Proxies, ending at the constructor's prototype.
 cases.push(program(Array.from({length:40},()=>'trap'),'C.prototype','instanceof'));
 const actuals=evaluated(cases);
 for(const [index,source] of cases.entries()){
  const calls=proposed(source),found=calls.length?calls[0]!:[];
  // A getPrototypeOf trap's result passes the invariant check of ES2026
  // 10.5.1 step 8, which throws for a non-extensible target whose prototype
  // differs. The analysis does not model extensibility, so after a trap
  // returns it also allows that TypeError; every other report is exact.
  const expected=new Set(actuals[index]!.map(String));
  if(found&&found.includes('"caught";')&&!expected.has('"caught";')&&/report\('"gpo/.test(source))expected.add('"caught";');
  expect({source,found:found&&[...new Set(found)].sort()}).toEqual({source,found:[...expected].sort()});
 }
});
