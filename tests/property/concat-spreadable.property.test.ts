import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Array.prototype.concat appends each item E (the receiver, then each
 * argument) whole, or its elements where IsConcatSpreadable(E) holds (ES2026
 * 23.1.3.2.1): never for a non-Object; ToBoolean(Get(E, @@isConcatSpreadable))
 * when that is not undefined (an own or inherited value or getter); otherwise
 * IsArray(E), which sees through a Proxy. Items cross every way of deciding
 * it, as receiver and as argument; the analysis must admit what node:vm
 * evaluates, and an Array with no @@isConcatSpreadable is spread only: it is
 * never itself an element of the result. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 try{vm.runInContext(source,context);}catch{}
 return typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source))[0]?.choices??null;

const S='Symbol.isConcatSpreadable';
const items=[
 '[f]','[[f]]','f','1','"ab"','{0: f, length: 1}',`(function () { var o = {0: f, length: 1}; o[${S}] = true; return o; })()`,
 `(function () { var a = [f]; a[${S}] = false; return a; })()`,`(function () { var a = [f]; a[${S}] = 0; return a; })()`,
 `(function () { var a = [f]; Object.defineProperty(a, ${S}, {get: function () { return false; }}); return a; })()`,
 'new Proxy([f], {})','new Proxy({0: f, length: 1}, {})','new (class extends Array {})(1).fill(f)','new Array(f)',
 '(function () { return arguments; })(f)','new Uint8Array(1)','Array.prototype',
];
const sites=[(item:string)=>`[].concat(${item})`,(item:string)=>`Array.prototype.concat.call(${item}, [])`,(item:string)=>`[0].concat(1, ${item})`];
const observations=['typeof r[0]','typeof r[1]','typeof r[2]','r.length + ""','typeof r[r.length - 1]'];

test('every concat item is admitted spread or whole as IsConcatSpreadable decides',()=>{
 let observed=0,total=0;
 for(const item of items)for(const site of sites)for(const observation of observations){
  total++;
  const source=`var f = function () {}, r = ${site(item)};\neval(${observation} + ";");\n`,expected=oracle(source);
  if(expected===null)continue;observed++;
  const admitted=choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected)}).toEqual({source,expected,admitted:true});
 }
 expect(observed).toBeGreaterThan(total*3/4);
},900_000);

test('an Array without @@isConcatSpreadable is never itself an element',()=>{
 for(const item of ['[f]','[f, f]','[f].concat([f])'])for(const site of sites){
  const source=`var f = function () {}, r = ${site(item)};\neval(typeof r[0] + ";" + typeof r[1] + ";");\n`,admitted=choices(source);
  expect({source,proven:admitted!==null,whole:(admitted??[]).some(choice=>choice.includes('object;'))}).toEqual({source,proven:true,whole:false});
 }
},300_000);
