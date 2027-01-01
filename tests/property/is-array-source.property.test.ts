import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* IsArray (ES2026 7.2.2) is true exactly for an Array exotic object, and
 * follows a Proxy to its target: the same condition that gives
 * Object.prototype.toString the builtinTag "Array" (20.1.3.6 step 4).
 * Array.isArray (23.1.2.2) answers it, and Array.prototype.concat spreads
 * an item by it when the item has no @@isConcatSpreadable
 * (IsConcatSpreadable, 23.1.3.2.1). So each value the program creates has
 * one answer: an array literal, an Array constructor's or native's result,
 * an Array subclass's instance and %Array.prototype% are arrays; an object
 * whose prototype is %Array.prototype%, the arguments object, a
 * TypedArray and a function are not. */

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

const ARRAYS=['[1]','[]','new Array(3)','Array(2)','Array.of(1)','Array.from("ab")','[1].map(function (v) { return v; })','JSON.parse("[1]")','new (class extends Array {})()','Array.prototype','[1].concat([2])','Object.keys({a: 1})'];
const OTHERS=['({})','({length: 1, 0: 1})','Object.create(Array.prototype)','(function () { return arguments; })(1)','function () {}','new Map()','new Int8Array(1)','"s"','1','null','undefined','Object("s")'];

test('Array.isArray answers IsArray of every value exactly',()=>{
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 for(const value of [...ARRAYS,...OTHERS]){
  const text=`var x = ${value};\neval(String(Array.isArray(x)) + ";");\n`;
  const expected=oracle(text),admitted=choices(text);
  if(expected===null||admitted?.length!==1||admitted[0]!==expected)mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
},600_000);

/* A site that may create an array or another object answers both; a Proxy
 * answers its target's IsArray (and a revoked one throws). */
test('a site of two kinds, and a Proxy, admit each answer',()=>{
 const mismatches:{text:string;expected:readonly string[];admitted:readonly string[]|null}[]=[];
 const pairs:[string,string][]=[['[1]','({})'],['new Array(1)','new Map()'],['Array.prototype','Object.prototype']];
 for(const [first,second] of pairs){
  const text=`var x = Math.random() < 0.5 ? ${first} : ${second};\neval(String(Array.isArray(x)) + ";");\n`;
  const admitted=choices(text);
  if(!admitted?.includes('true;')||!admitted.includes('false;'))mismatches.push({text,expected:['true;','false;'],admitted});
 }
 for(const target of ['[]','{}']){
  const text=`var x = new Proxy(${target}, {});\neval(String(Array.isArray(x)) + ";");\n`;
  const expected=oracle(text)!,admitted=choices(text);
  if(!admitted?.includes(expected))mismatches.push({text,expected:[expected],admitted});
 }
 expect(mismatches).toEqual([]);
},600_000);

/* concat appends a non-array item as one element and an array item's
 * elements: [].concat(x)[0] is never the array x itself, and is x for
 * any other object (an index read of the result may also be undefined,
 * so only the array's answer is exact). Arrays whose elements the
 * analysis does not know (an Array constructor's or a subclass's) are
 * left out: their element may be any value, x included. */
test('concat spreads exactly the arrays',()=>{
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 const arrays=['[1]','[1].map(function (v) { return v; })','JSON.parse("[1]")','[1].concat([2])','Object.keys({a: 1})','Array.from("ab")'];
 const others=OTHERS.filter(value=>value.startsWith('(')||value.startsWith('new')||value.startsWith('Object'));
 for(const value of [...arrays,...others]){
  const text=`var x = ${value};\nvar a = [].concat(x);\neval((a[0] === x ? "whole" : "spread") + ";");\n`;
  const expected=oracle(text),admitted=choices(text);
  const exact=arrays.includes(value);
  if(expected===null||!admitted?.includes(expected)||exact&&admitted.length!==1)mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
},600_000);
