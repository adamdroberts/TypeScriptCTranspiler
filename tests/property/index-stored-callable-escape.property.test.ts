import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A native invokes a value it reaches only as a protocol method (a named or
 * Symbol key: toString, valueOf, @@iterator, ...) or as a callback in one of
 * its callable positions, never through a canonical numeric key (ES2026
 * 23.1.3: Array.prototype natives read and store elements, they do not call
 * them). A program function stored at an index of an object handed to such
 * a native stays uncalled, so its write to `w` never happens: the eval
 * source is exactly the original. Every storage form (array literal, push,
 * computed numeric write, a numeric property of a plain object) crosses
 * every non-calling native. Programs where the function does run (as a
 * callback, as an element's toString under join, called by a program
 * callback that receives it) are generated too; for every program the
 * analysis must admit what node:vm evaluates. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string {
 const sources:string[]=[];
 vm.runInContext(source,vm.createContext({eval:(text:unknown)=>{sources.push(String(text));}}));
 return sources[0]!;
}

const stores=[
 'var holder = [F];',
 'var holder = []; holder.push(F);',
 'var holder = []; var i = 0; holder[i] = F;',
 'var holder = {0: F, length: 1};',
 'var holder = [0, [F]];',
];
const readers=[
 'list.concat(holder);','list.concat(1, holder);','list.indexOf(holder);','list.lastIndexOf(holder);','list.includes(holder);',
 'list.push(holder);','list.unshift(holder);','list.concat(holder).slice();','Array.prototype.concat.call(holder, list);',
];
// The function runs: as a callback, as an element's toString under join.
const callers=['list.forEach(F);','[holder].join();','list.map(F);','holder.forEach ? holder.forEach(function (g) { if (typeof g === "function") g("2;"); }) : 0;'];

test('a function stored at an index of an object a native only reads is never called',()=>{
 let cases=0;
 for(const store of stores)for(const reader of [...readers,...callers]){
  const calls=callers.includes(reader);
  const prefix=reader==='[holder].join();'?'var F = function (a) { w = "3;"; return ""; }; F.toString = F;':'var F = function (a) { w = String(a) + ";"; };';
  const source=`var w = "1;";\n${prefix}\n${store}\nvar list = [0];\n${reader}\neval(w);\n`;
  const expected=oracle(source),choices=sourceEvaluationInvocations(program(source))[0]?.choices??null;
  expect({source,admitted:choices===null||choices.includes(expected)}).toEqual({source,admitted:true});
  if(!calls){cases++;expect({source,choices}).toEqual({source,choices:['1;']});}
 }
 expect(cases).toBe(stores.length*readers.length);
},600_000);
