import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Array.prototype.concat (ES2026 23.1.3.2) returns a fresh Array holding its
 * receiver O and each argument E, or their elements where IsConcatSpreadable
 * selects them. A program function placed there is called by the program
 * through the result, so its write to `w` must be admitted. Each generated
 * program reaches one concat site several times (a direct call, `call`,
 * `apply`, a shared wrapper function, a loop), first with values that do not
 * hold the function and then with values that do, in the receiver or an
 * argument, spread or not; the analysis must admit what node:vm evaluates. */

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

// The value holding F at the later reach, and where in the result F lands.
const holders=[{value:'F',index:0},{value:'[F]',index:0},{value:'[0, F]',index:1}];
const earlier=['1','[0]','"s"','{}'];
// A concat site reached with `first` then `second`: as receiver or argument.
const sites=[
 (first:string,second:string)=>`var c = [].concat; c.call(${first}); var r = c.call(${second});`,
 (first:string,second:string)=>`function g(a) { return Array.prototype.concat.call(a); } g(${first}); var r = g(${second});`,
 (first:string,second:string)=>`function g(a) { return [].concat(a); } g(${first}); var r = g(${second});`,
 (first:string,second:string)=>`function g(a) { return Array.prototype.concat.apply([], [a]); } g(${first}); var r = g(${second});`,
 (first:string,second:string)=>`var inputs = [${first}, ${second}], r; for (var i = 0; i < 2; i++) r = [].concat(inputs[i]);`,
];

test('a function reached through a concat result is admitted wherever a site collects it',()=>{
 let cases=0;
 for(const site of sites)for(const holder of holders)for(const first of earlier){
  const source=`var w = "1;";\nvar F = function () { w = "2;"; };\n${site(first,holder.value)}\nvar e = r[${holder.index}] === F ? r[${holder.index}] : r[${holder.index + 1}]; if (typeof e === "function") e();\neval(w);\n`;
  const expected=oracle(source),choices=sourceEvaluationInvocations(program(source))[0]?.choices??null;
  expect({source,expected,admitted:choices===null||choices.includes(expected)}).toEqual({source,expected,admitted:true});
  cases++;
 }
 expect(cases).toBe(sites.length*holders.length*earlier.length);
},600_000);
