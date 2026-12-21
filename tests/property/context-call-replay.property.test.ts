import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A higher-order function (one that calls its own parameter, as
 * `compareIf(a, b, test, compare)` does, or passes it in a callback position
 * of another higher-order function, as a wrapper forwarding a callback does)
 * replays the calls in its body for
 * each invocation, with that invocation's callee and arguments, and an
 * argument read under a call of a parameter predicate (`test(a) ? f(a) : …`)
 * is narrowed by the predicates that invocation passes. A replay nested in
 * a replay of the same function (direct or mutual recursion) selects the
 * function's context for the callback values it passes, shared by every
 * such replay with the same callbacks. Its shared body invokes those calls
 * only once some activation cannot replay (a construction, an escape to
 * native or unknown code), so a callback's parameters are bound from the
 * values its own callers pass, not from every caller of the higher-order
 * function.
 *
 * Generated predicate/callback pairs through wrapper chains of varying
 * depth, through a self-recursive wrapper and through a mutually recursive
 * pair are checked against the Node 26 reference for exact choices;
 * `.call` and native-callback activations (which lift the shared body) are
 * checked for soundness; a 64-deep wrapper chain is analysed in bounded
 * time. */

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

// Each pair: a value, the predicate that admits it and the callback that
// turns only that type into a source (any other type gives "bad;").
const pairs=[
 {value:'{k:"o;"}',predicate:'function isObj(v){return typeof v==="object";}',name:'isObj',callback:'function fo(o){return typeof o==="object"?o.k:"bad;";}',callee:'fo'},
 {value:'"s;"',predicate:'function isStr(v){return typeof v==="string";}',name:'isStr',callback:'function fs(s){return typeof s==="string"?s:"bad;";}',callee:'fs'},
 {value:'7',predicate:'function isNum(v){return typeof v==="number";}',name:'isNum',callback:'function fn(n){return typeof n==="number"?n+";":"bad;";}',callee:'fn'},
 {value:'function(){return "f;";}',predicate:'const isFn=v=>typeof v==="function";',name:'isFn',callback:'function ff(g){return typeof g==="function"?g():"bad;";}',callee:'ff'},
];
type Shape='chain'|'recursive'|'mutual'|'call'|'native';
function program(depth:number,order:readonly number[],shape:Shape):string {
 const wrappers=[`function w0(a,test,f){return test(a)?f(a):"n;";}`];
 for(let level=1;level<=depth;level++)wrappers.push(shape==='recursive'&&level===depth
  ?`function w${level}(a,test,f,n){return n>0?w${level}(a,test,f,n-1):w${level-1}(a,test,f);}`
  :shape==='mutual'&&level===depth
  ?`function m${level}(a,test,f,n){return m${level}b(a,test,f,n);}function w${level}(a,test,f,n){return n>0?m${level}(a,test,f,n-1):w${level-1}(a,test,f);}function m${level}b(a,test,f,n){return w${level}(a,test,f,n);}`
  :`function w${level}(a,test,f){return w${level-1}(a,test,f);}`);
 const call=(pair:typeof pairs[number])=>{
  const args=`${pair.value},${pair.name},${pair.callee}`;
  if(shape==='recursive'||shape==='mutual')return `w${depth}(${args},2)`;
  if(shape==='call')return `w${depth}.call(null,${args})`;
  if(shape==='native')return `Reflect.apply(w${depth},null,[${args}])`;
  return `w${depth}(${args})`;
 };
 return [...pairs.map(pair=>pair.predicate+pair.callback),...wrappers,...order.map(index=>`eval(${call(pairs[index]!)});`)].join('\n');
}

test('higher-order calls through wrapper chains and recursion propose exactly each call\'s source, and lifted activations stay sound',()=>{
 const cases:{source:string;exact:boolean}[]=[];
 for(let seed=1;seed<=40;seed++){
  const random=rng(seed),depth=Math.floor(random()*4),count=1+Math.floor(random()*4);
  const order=Array.from({length:count},()=>Math.floor(random()*pairs.length));
  cases.push({source:program(depth,order,'chain'),exact:true});
  cases.push({source:program(Math.max(depth,1),order,seed%2?'recursive':'mutual'),exact:true});
  cases.push({source:program(Math.max(depth,1),order,seed%2?'call':'native'),exact:false});
 }
 const actuals=evaluated(cases.map(entry=>entry.source));
 for(const [index,{source,exact}] of cases.entries()){
  const choices=proposed(source),values=actuals[index]!;
  expect({source,count:choices.length}).toEqual({source,count:values.length});
  for(const [position,value] of values.entries()){
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
   if(exact)expect({source,position,choices:choices[position]}).toEqual({source,position,choices:[value as string]});
  }
 }
},600_000);

test('a 64-deep chain of higher-order wrappers is analysed in bounded time and stays exact',()=>{
 const source=program(64,[0,1,2,3,1,0],'chain'),started=performance.now(),choices=proposed(source),elapsed=performance.now()-started;
 expect(choices).toEqual([['o;'],['s;'],['7;'],['f;'],['s;'],['o;']]);
 expect(elapsed).toBeLessThan(60_000);
},300_000);
