import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/** The global conversion functions reach a Proxy argument only through the
 * conversions they apply. ToString, ToNumber, ToNumeric, ToBigInt and
 * ToPropertyKey (ES2026 7.1) call ToPrimitive (7.1.1), which reads
 * @@toPrimitive (GetMethod) and then, in OrdinaryToPrimitive, "toString" and
 * "valueOf" with [[Get]], and calls what it finds. Boolean (ToBoolean, 7.1.2)
 * reads nothing. So String, Number, BigInt, Symbol, Boolean, isNaN, isFinite,
 * parseInt, parseFloat, the URI functions, escape and unescape never call a
 * Proxy's set, defineProperty, deleteProperty, has, ownKeys,
 * getOwnPropertyDescriptor, getPrototypeOf, setPrototypeOf, isExtensible or
 * preventExtensions trap.
 *
 * Object.prototype.toString reads only @@toStringTag (IsArray of a Proxy
 * asks its target), toLocaleString is Invoke(O, "toString"), and valueOf
 * is ToObject. The Map, Set, WeakMap and WeakSet members other than forEach
 * and getOrInsertComputed check their receiver's internal slot (a Proxy has
 * none: a TypeError) and compare keys by SameValueZero (24.1.3, 24.2.4,
 * 24.3.3, 24.4.3); Array.isArray asks a Proxy's target (7.2.2);
 * Function.prototype.toString inspects only its receiver (20.2.3.5); the
 * primitive prototypes' valueOf and toString check their receiver's value
 * slot (thisNumberValue and the like), and Number's and BigInt's toString
 * convert their radix (21.1.3.6, 21.2.3.3).
 *
 * Generated programs call each function, as a call and (where it constructs)
 * with `new`, on a Proxy whose every trap reports its name through eval, the
 * get trap with the key it reads. The proposals must equal Node 26's reports
 * exactly. Before this change each of these functions, having no entry in
 * NATIVE_PROXY_INTERNAL_METHODS, installed every trap on its arguments with
 * unknown operands, so every trap was proposed and the get trap's key was
 * unknown. */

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

const TRAPS:Readonly<Record<string,string>>={get:'t,k,r',set:'t,k,v,r',has:'t,k',defineProperty:'t,k,d',deleteProperty:'t,k',ownKeys:'t',getOwnPropertyDescriptor:'t,k',getPrototypeOf:'t',setPrototypeOf:'t,v',isExtensible:'t',preventExtensions:'t'};
// Every trap reports itself through the one eval site and then forwards;
// the get trap also reports the key it reads.
const HANDLER='{'+Object.entries(TRAPS).map(([trap,formals])=>`${trap}(${formals}){report(${trap==='get'?'"get:"+(typeof k==="symbol"?k.description:k)+";"':`"${trap};"`});return Reflect.${trap}(${formals});}`).join(',')+'}';
// The target converts to a primitive through its own methods.
const TARGET='{toString(){return "1";},valueOf(){return 1;}}';
const CALLS=['String(p)','Number(p)','BigInt(p)','Symbol(p)','Boolean(p)','isNaN(p)','isFinite(p)','parseInt(p)','parseInt("1",p)','parseFloat(p)',
 'encodeURI(p)','encodeURIComponent(p)','decodeURI(p)','decodeURIComponent(p)','escape(p)','unescape(p)','new String(p)','new Number(p)','new Boolean(p)',
 'Object.prototype.toString.call(p)','Object.prototype.toLocaleString.call(p)','Object.prototype.valueOf.call(p)',
 // Natives that perform no internal method on a Proxy operand or receiver.
 ...['Map','Set','WeakMap','WeakSet'].flatMap(kind=>{const write=kind.endsWith('Map')?'set':'add';return [
  `${kind}.prototype.has.call(p,1)`,`${kind}.prototype.delete.call(p,1)`,`${kind}.prototype.${write}.call(p,1,1)`,
  `new ${kind}().has(p)`,`new ${kind}().delete(p)`,`new ${kind}().${write}(p,p)`,
  ...kind.endsWith('Map')?[`${kind}.prototype.get.call(p,1)`,`new ${kind}().get(p)`,`new ${kind}().getOrInsert(p,p)`]:[],
  ...kind.startsWith('Weak')?[]:[`${kind}.prototype.clear.call(p)`,`Object.getOwnPropertyDescriptor(${kind}.prototype,"size").get.call(p)`,`${kind}.prototype.values.call(p)`,`${kind}.prototype.entries.call(p)`],
 ];}),
 'Array.isArray(p)','Function.prototype.toString.call(p)',
 'String.prototype.toString.call(p)','String.prototype.valueOf.call(p)','Number.prototype.valueOf.call(p)','Boolean.prototype.toString.call(p)','Boolean.prototype.valueOf.call(p)',
 'Symbol.prototype.toString.call(p)','Symbol.prototype.valueOf.call(p)','BigInt.prototype.valueOf.call(p)','Number.prototype.toString.call(p)','BigInt.prototype.toString.call(p)',
 // The radix is converted (ToIntegerOrInfinity).
 '(5).toString(p)','(5n).toString(p)'];

test('a conversion function reaches a Proxy argument only through its conversion\'s [[Get]]s',()=>{
 const sources=CALLS.map(call=>`function report(s){eval(s);}var p=new Proxy(${TARGET},${HANDLER});try{${call};}catch(e){}`);
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  // No invocation record: the eval site never runs, so nothing is proposed.
  const calls=proposed(source),found=calls.length?calls[0]!:[];
  expect({call:CALLS[index],found:found&&[...new Set(found)].sort()}).toEqual({call:CALLS[index],found:[...new Set(actuals[index]!.map(String))].sort()});
 }
});
