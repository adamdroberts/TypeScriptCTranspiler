import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* An instance a builtin constructor creates may own properties the program
 * never wrote: an Array the Array constructor fills (ES2026 23.1.1.1), a
 * String wrapper's index keys (10.4.3), an Error's message (20.5.1.1). A
 * read whose key the analysis does not know (a computed index, a key chosen
 * at run time) may name one of them, so its value must be admitted beside
 * the program's own writes. Instances cross key expressions and prior
 * writes; the analysis must admit what node:vm evaluates. */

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

const instances=['new Array(f)','Array(f, 2)','new Array(f, "x", 3)','new String("ab")','new Error("m")','new AggregateError([f], "m")','new Date(0)','new Map()','new Object()','new Boolean(true)'];
const keys=['o.length - 1','n','n - 1','String(n - 1)','"mes" + s','s ? "length" : "0"','[n][0]','Math.floor(Math.random())','Math.floor(Math.random()) + 1'];
const writes=['','o.extra = 1;','o[5] = f;'];

test('a read of an unknown key of a builtin instance admits its native own values',()=>{
 let observed=0,total=0;
 for(const instance of instances)for(const key of keys)for(const write of writes){
  total++;
  const source=`var f = function () {}, n = [1, 2].length - 1, s = "sage", o = ${instance};\n${write}\neval(typeof o[${key}] + ";");\n`,expected=oracle(source);
  if(expected===null)continue;observed++;
  const admitted=choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected)}).toEqual({source,expected,admitted:true});
 }
 expect(observed).toBe(total);
},900_000);
