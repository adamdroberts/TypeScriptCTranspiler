import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Object.prototype.toString (ES2026 20.1.3.6) takes builtinTag from the
 * receiver's internal slots: "Array" for an Array exotic object, "Error" for
 * [[ErrorData]], "Boolean", "Number", "String", "Date" or "RegExp" for the
 * matching slot, "Function" for [[Call]], else "Object". A string
 * @@toStringTag found on the receiver or its prototype chain replaces it.
 * So an instance of a builtin constructor converts to a known string
 * whatever its prototype (subclassed, replaced with null, or tagged by the
 * program), and ToString of it (7.1.1.1) reaches that method when its chain
 * leads to %Object.prototype%.toString. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({});context.eval=(text:unknown)=>{sources.push(text);};
 try{vm.runInContext(source,context);}catch{return null;}
 return sources.length===1&&typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source),{host:'runtime',roots:['source.js']})[0]?.choices??null;
/** Every mismatch at once, so a failure lists the whole partition. An
 * exact check wants the one string the program converts to; a sound one
 * (a later store or prototype change, which the flow-insensitive analysis
 * joins with the state before it) wants that string among those admitted. */
function check(texts:readonly string[],mode:'exact'|'sound',expectation?:string):void {
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 for(const text of texts){
  const expected=oracle(text);
  if(expectation!==undefined)expect({text,expected}).toEqual({text,expected:expectation});
  if(expected===null)continue;
  const admitted=choices(text);
  if(mode==='exact'?admitted?.length!==1||admitted[0]!==expected:!admitted?.includes(expected))mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
}

const CONSTRUCTIONS:readonly [string,string][]=[
 ['ArrayBuffer','new ArrayBuffer(0)'],['SharedArrayBuffer','new SharedArrayBuffer(0)'],['DataView','new DataView(new ArrayBuffer(1))'],
 ['Map','new Map()'],['Set','new Set()'],['WeakMap','new WeakMap()'],['WeakSet','new WeakSet()'],['WeakRef','new WeakRef({})'],
 ['FinalizationRegistry','new FinalizationRegistry(function () {})'],['Promise','new Promise(function () {})'],
 ['Date','new Date(0)'],['RegExp','new RegExp("a")'],['Error','new Error("m")'],['TypeError','new TypeError("m")'],
 ['AggregateError','new AggregateError([], "m")'],['Int8Array','new Int8Array(2)'],['Float64Array','new Float64Array(1)'],
 ['Boolean','new Boolean(true)'],['Number','new Number(1)'],['String','new String("s")'],['Array','new Array(2)'],['Object','new Object()'],
];
const SHAPES:readonly ((construct:string,name:string)=>string)[]=[
 construct=>`var x = ${construct};`,
 (_construct,name)=>`class C extends ${name} {}\nvar x = new C(${name==='DataView'?'new ArrayBuffer(1)':name==='WeakRef'?'{}':name==='FinalizationRegistry'||name==='Promise'?'function () {}':''});`,
 construct=>`var x = ${construct};\nObject.setPrototypeOf(x, null);`,
 construct=>`var x = ${construct};\nx[Symbol.toStringTag] = "T";`,
];

/* A %Promise% subclass's instance is the promise its super() creates; the
 * derived construction's own receiver stays unknown beside it (an open
 * item in docs/todo.md), so that one shape is not yet exact. */
test('builtin instances convert through their builtinTag and @@toStringTag',()=>{
 for(const [index,shape] of SHAPES.entries())
  check(CONSTRUCTIONS.filter(([name])=>index!==1||name!=='Promise').map(([name,construct])=>`${shape(construct,name)}\neval(Object.prototype.toString.call(x) + ";");\n`),index<2?'exact':'sound');
},900_000);

test('ToString of a builtin instance reaches Object.prototype.toString',()=>{
 const texts:string[]=[];
 for(const [name,construct] of CONSTRUCTIONS){
  if(['Date','RegExp','Error','TypeError','AggregateError','Int8Array','Float64Array','Boolean','Number','String','Array','Object'].includes(name))continue;
  for(const observe of ['String(x)','"" + x','`${x}`']){
   const text=`var x = ${construct};\neval(${observe} + ";");\n`;
   texts.push(text);
  }
 }
 check(texts,'exact');
},900_000);

test('a deleted @@toStringTag falls back to builtinTag',()=>{
 check(['Map','ArrayBuffer','Promise','DataView'].map(name=>`delete ${name}.prototype[Symbol.toStringTag];\nvar x = ${CONSTRUCTIONS.find(([entry])=>entry===name)![1]};\neval(Object.prototype.toString.call(x) + ";");\n`),'sound','[object Object];');
},900_000);

/* A builtin function object (a global function, a constructor, a native
 * method) has [[Call]]: builtinTag "Function" (20.1.3.6 step 6). A
 * namespace object is ordinary, and %Array.prototype% is an Array exotic
 * object. Boxed primitives take the builtinTag of their slot, or "Object"
 * for a BigInt or Symbol object. */
test('builtin objects and boxed primitives have their builtinTag',()=>{
 const values=['parseInt','Int8Array','Object.prototype.toString','Array.prototype.push','Math','JSON','Reflect','Atomics','Array.prototype','Object(1n)','Object(Symbol())','Object(1)','Object("s")','Object(true)'];
 check(values.map(value=>`var x = ${value};\neval(Object.prototype.toString.call(x) + ";");\n`),'exact');
 check(values.map(value=>`var x = ${value};\nObject.setPrototypeOf(x, null);\neval(Object.prototype.toString.call(x) + ";");\n`),'sound');
},900_000);

/* An allocation site whose constructor may be either of two callables
 * creates objects of both kinds: the conversion admits each one's string. */
test('a site constructing more than one kind admits every builtinTag',()=>{
 const kinds=['Error','Map','Int8Array','Array','Date','RegExp','Number','function () {}','class extends TypeError {}','class extends Map {}','class { constructor() { return new Date(0); } }'];
 const mismatches:{text:string;expected:string[];admitted:readonly string[]|null}[]=[];
 for(const first of kinds)for(const second of kinds){
  if(first===second)continue;
  const text=`function make(F) { return new F(); }\nvar F = Math.random() < 0.5 ? ${first} : ${second};\nvar x = make(F);\neval(Object.prototype.toString.call(x) + ";");\n`;
  const expected=[first,second].map(kind=>oracle(`var x = new (${kind})();\neval(Object.prototype.toString.call(x) + ";");\n`)!);
  const admitted=choices(text);
  if(!admitted||expected.some(value=>!admitted.includes(value)))mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
},900_000);
