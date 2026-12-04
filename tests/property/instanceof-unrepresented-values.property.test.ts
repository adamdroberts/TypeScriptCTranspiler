import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* OrdinaryHasInstance (ES2026 7.3.21) walks O's prototype chain with
 * [[GetPrototypeOf]]: false for a primitive, true when the chain reaches
 * C.prototype. A value a native returns that the analysis does not
 * represent (WeakRef.prototype.deref's target, Object.groupBy's groups),
 * a Proxy whose getPrototypeOf trap answers, or a chain through such a
 * value may reach any prototype. Values cross constructors; the analysis
 * must admit what node:vm evaluates, and a primitive stays exactly false. */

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

const values=[
 'new WeakRef(new Map()).deref()','new WeakRef([]).deref()','new WeakRef(new Date(0)).deref()','Object.groupBy([1], function () { return "a"; }).a',
 'new Proxy({}, {getPrototypeOf: function () { return Array.prototype; }})','new Proxy([], {})',
 'Object.create(new WeakRef(Map.prototype).deref())','Object.create(new WeakRef({}).deref())','[]','new Map()','1','"s"',
];
const constructors=['Map','Array','Date','Object','Number'];

test('instanceof admits every answer a value can give',()=>{
 let observed=0,total=0;
 for(const value of values)for(const constructor of constructors){
  total++;
  const source=`var x = ${value};\neval(String(x instanceof ${constructor}) + ";");\n`,expected=oracle(source);
  if(expected===null)continue;observed++;
  const admitted=choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected)}).toEqual({source,expected,admitted:true});
 }
 expect(observed).toBe(total);
},600_000);

test('a primitive is never an instance',()=>{
 for(const value of ['1','"s"','undefined','null','true'])for(const constructor of constructors){
  const source=`var x = ${value};\neval(String(x instanceof ${constructor}) + ";");\n`;
  expect({source,admitted:choices(source)}).toEqual({source,admitted:['false;']});
 }
},300_000);
