import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* for-in lists the enumerable String keys of an object and of each object
 * on its prototype chain (EnumerateObjectProperties, ES2026 14.7.5.9).
 *
 * A built-in's own function and value properties are non-enumerable (ES2026
 * clause 18: "Every other data property described in clauses 19 through 28
 * ... has the attributes { [[Writable]]: true, [[Enumerable]]: false,
 * [[Configurable]]: true }"), so a for-in over Object, Math, JSON, Reflect
 * or another built-in lists only the keys the program adds.
 *
 * An instance a built-in constructor creates owns natively exactly the keys
 * its algorithm defines: none for `new Object()`, OrdinaryCreateFromConstructor
 * of Object with another NewTarget (20.1.1.1), a Number, Boolean or Date
 * (21.1.1.1, 20.3.1.1, 21.4.2.1), a Map, Set or WeakMap (24.1.1.1, 24.2.2.1,
 * 24.3.1.1). Its for-in keys are the ones the program stores and the
 * enumerable keys of its prototype chain, whose built-in members are
 * non-enumerable too.
 *
 * A loop whose object enumerates nothing never runs its body (ForIn/OfBodyEvaluation
 * step 6.c returns at the first done step), so an eval in that body
 * evaluates nothing, whatever its loop binding's form.
 *
 * Generated programs cross the enumerated object, what the program adds to
 * it and to its prototype chain, and the loop binding's form. Each is
 * checked against the Node 26 reference: the proposed sources must include
 * every source Node evaluates, and equal them for every lexical binding (a
 * `var` binding is also undefined before the loop, which the analysis keeps).
 * The depth case compares a built-in-constructed object with many stored
 * keys recursively, the structural comparison the Test262 harness does. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):unknown[][] {
 // Each program runs in its own realm: one that adds to Object.prototype
 // or to a built-in must not change what another enumerates.
 const driver='const vm=require("vm");const sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source,{eval:value=>{seen.push(value);}});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}
function check(sources:readonly string[],exact:(source:string)=>boolean):void {
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source),actual=[...new Set(actuals[index]!.map(String))].sort();
  const found=choices.length?choices[0]:[];
  expect({source,missing:found===null?'unresolved':actual.filter(value=>!found.includes(value))}).toEqual({source,missing:[]});
  if(exact(source))expect({source,found:found&&[...new Set(found)].sort()}).toEqual({source,found:actual});
 }
}

const DECLARATIONS=['var','let','const'] as const;
const PRELUDE='var e,q,r,w,x,y;';
const INSTANCES:readonly (readonly [string,string])[]=[
 ['','new Object()'],
 ['','Reflect.construct(Object,[])'],
 ['function F(){}F.prototype.r=1;','Reflect.construct(Object,[],F)'],
 ['var o={q:1};','new Object(o)'],
 ['','Object(5)'],
 ['','new Number(5)'],
 ['','new Boolean(false)'],
 ['','new Date(0)'],
 ['','new Map([[1,2]])'],
 ['','new Set([1])'],
 ['','new WeakMap()'],
];
const CHAINS=['','Object.prototype.e=1;'] as const;

test('an instance a built-in constructs enumerates the keys the program gives it',()=>{
 const sources:string[]=[];
 for(const [setup,instance] of INSTANCES)for(const chain of CHAINS)for(const stores of ['','p.x=1;p.y=2;'])for(const declaration of DECLARATIONS)
  sources.push(`${PRELUDE}${setup}${chain}var p=${instance};${stores}for(${declaration} k in p)eval(k+";");`);
 sources.push(`${PRELUDE}Date.prototype.w=1;var p=new Date(0);p.x=1;for(const k in p)eval(k+";");`);
 sources.push(`${PRELUDE}Map.prototype.w=1;var p=new Map();p.x=1;for(const k in p)eval(k+";");`);
 sources.push(`${PRELUDE}Map.prototype.w=1;var p=new Set();p.x=1;for(const k in p)eval(k+";");`);
 sources.push(`${PRELUDE}var p=new String("ab");p.x=1;for(const k in p)eval(k+";");`);
 check(sources,source=>!/for\(var /.test(source));
},600_000);

const BUILTINS=['Object','Math','JSON','Reflect','Array','Promise','Date','String','globalThis.Object'] as const;
test('a built-in enumerates only the keys the program adds to it',()=>{
 const sources:string[]=[];
 for(const builtin of BUILTINS)for(const added of ['',`${builtin}.x=1;`,`Object.defineProperty(${builtin},"y",{value:1,enumerable:true});`])for(const declaration of DECLARATIONS)
  sources.push(`${PRELUDE}${added}for(${declaration} k in ${builtin})eval(k+";");`);
 check(sources,source=>!/for\(var /.test(source)||!/\.x=|"y"/.test(source));
},600_000);

test('a for-in over an object with no enumerable key never runs its body',()=>{
 const sources:string[]=[];
 for(const object of ['{}','[]','Object.create(null)','null','undefined','new Object()','Object.create({})'])for(const declaration of DECLARATIONS)
  sources.push(`${PRELUDE}var s="q;";for(${declaration} k in ${object})eval(s);`);
 check(sources,()=>true);
},600_000);

const depth=24;
test(`a recursive comparison of a built-in-constructed object with ${depth} stored keys`,()=>{
 const stores=Array.from({length:depth},(_,index)=>`p.k${index}={v:${index}};`).join('');
 const source=`function eq(a,b){return typeof a==="object"&&a!==null?struct(a,b):a===b;}function struct(a,b){for(var k in a){if(!eq(a[k],b[k]))return false;}return true;}var p=Reflect.construct(Object,[]);${stores}var t=eq(p,p);eval("q;");`;
 check([source],()=>true);
},600_000);
