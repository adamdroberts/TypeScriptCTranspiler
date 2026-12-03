import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Array.from on %Array% (ES2026 23.1.2.1) returns a new Array of the items'
 * values, each passed through mapfn (Call(mapfn, thisArg, « value, k »))
 * unless mapfn is undefined; a mapfn that is not callable throws a TypeError
 * before any iteration, and what mapfn throws propagates. Array called as a
 * function constructs (23.1.1.1). Programs cross item forms (an array, an
 * array-like, an iterable), mapfn forms (undefined, returning a String, the
 * value, thisArg's member, a function, throwing, not callable) and readers
 * (an element, a call of an element, the caught exception, a conversion of
 * the result). The analysis must admit what node:vm evaluates; where mapfn
 * returns a String literal read back as r[0], that literal is the only
 * choice. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 // A throw that escapes the program ends it before any later eval.
 try{vm.runInContext(source,vm.createContext({eval:(text:unknown)=>{sources.push(text);}}));}catch{}
 return typeof sources[0]==='string'?sources[0]:null;
}

const items=['["5;"]','{length: 1, 0: "5;"}','new Set(["5;"])'];
const mappings=[
 {mapfn:'undefined',literal:false},{mapfn:'function () { return "1;"; }',literal:true},{mapfn:'function (v) { return v; }',literal:false},
 {mapfn:'function () { return this.s; }, {s: "2;"}',literal:false},{mapfn:'function () { return function () { w = "3;"; }; }',literal:false},
 {mapfn:'function () { throw "4;"; }',literal:false},{mapfn:'5',literal:false},
];
const readers=[
 'var r; try { r = Array.from(@)[0]; } catch (e) { r = e; } eval(r);',
 'var r = Array.from(@); if (typeof r[0] === "function") r[0](); eval(w);',
 'var r; try { r = Array.from(@); } catch (e) { r = [e]; } try { new Uint8Array(r); } catch (e) { r = e; } eval(typeof r === "string" ? r : "0;");',
];

test('Array.from maps each value through mapfn on a new Array',()=>{
 let literal=0;
 for(const item of items)for(const {mapfn,literal:exact} of mappings)for(const [index,reader] of readers.entries()){
  const source=`var w = "1;";\n${reader.replace('@',()=>`${item}, ${mapfn}`)}\n`;
  const expected=oracle(source),choices=sourceEvaluationInvocations(program(source))[0]?.choices??null;
  if(expected!==null)expect({source,expected,admitted:choices===null||choices.includes(expected)}).toEqual({source,expected,admitted:true});
  if(exact&&index===0){literal++;expect({source,choices}).toEqual({source,choices:[expected]});}
 }
 expect(literal).toBe(items.length);
},600_000);

test('Array called as a function constructs a new Array',()=>{
 for(const args of ['','1, 2','"5;"','[]']){
  const source=`var r = "0;"; try { new Uint8Array(Array(${args})); } catch (e) { r = e; } eval(r);\neval(String(Array.isArray(Array(${args}))));\n`;
  const invocations=sourceEvaluationInvocations(program(source));
  expect({source,first:invocations[0]?.choices}).toEqual({source,first:['0;']});
  expect({source,second:invocations[1]?.choices?.includes('true')}).toEqual({source,second:true});
 }
},600_000);
