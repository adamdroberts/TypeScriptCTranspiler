import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* %TypedArray%.prototype.values, keys and entries (ES2026 23.2.3.37,
 * 23.2.3.19, 23.2.3.7) and @@iterator (the same function as values) return
 * CreateArrayIterator(O, kind) after ValidateTypedArray: an Array Iterator
 * whose next yields the TypedArray's element values (Numbers, or BigInts
 * for the BigInt kinds), its indices, or [index, value] pairs. So for-of,
 * spread and Array.from over a TypedArray yield values of its element type
 * only, and a receiver that is no TypedArray is a TypeError. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({});context.eval=(text:unknown)=>{sources.push(text);};
 try{vm.runInContext(source,context);}catch{return null;}
 return sources.length?String(sources[0]):null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source),{host:'runtime',roots:['source.js']})[0]?.choices??null;

const KINDS=['Int8Array','Uint8ClampedArray','Float64Array','BigInt64Array','BigUint64Array'];
const FORMS:readonly ((array:string)=>string)[]=[
 array=>`for (var v of ${array}) eval(typeof v + ";");`,
 array=>`var a = [...${array}]; eval(typeof a[0] + ";");`,
 array=>`var it = ${array}.values(); eval(typeof it.next().value + ";");`,
 array=>`var it = ${array}[Symbol.iterator](); eval(typeof it.next().value + ";");`,
 array=>`for (var k of ${array}.keys()) eval(typeof k + ";");`,
 array=>`for (var [k, v] of ${array}.entries()) eval(typeof v + ";");`,
 array=>`var a = Array.from(${array}); eval(typeof a[0] + ";");`,
];

/* The iteration's values are the element type's; a read past the end (or
 * of an exhausted iterator) may also give undefined, so the expected
 * answer must be admitted and nothing outside it and undefined. */
test('TypedArray iteration yields its element type',()=>{
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 for(const kind of KINDS)for(const form of FORMS){
  const text=form(`new ${kind}(2)`)+'\n',expected=oracle(text),admitted=choices(text);
  if(expected===null||!admitted?.includes(expected)||admitted.some(choice=>choice!==expected&&choice!=='undefined;'))mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
},900_000);

test('a TypedArray iterator method on another receiver is a TypeError',()=>{
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 for(const method of ['values','keys','entries'])for(const receiver of ['[1]','({})','new ArrayBuffer(2)']){
  const text=`try { Object.getPrototypeOf(Int8Array.prototype).${method}.call(${receiver}); } catch (e) { eval(typeof e + ";"); }\n`;
  const expected=oracle(text),admitted=choices(text);
  if(expected===null||!admitted?.includes(expected))mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
},900_000);
