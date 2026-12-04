import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A TypedArray is an exotic object (ES2026 10.4.5) whose integer-indexed
 * elements no property stores: [[Get]] of a CanonicalNumericIndexString is
 * TypedArrayGetElement (a Number, a BigInt for a BigInt kind, or undefined
 * out of bounds), [[GetOwnProperty]] is a data descriptor exactly for a
 * valid integer index, and [[OwnPropertyKeys]] lists the indices first.
 * Programs cross constructions (kinds, views, subclasses), prior writes and
 * every way a program observes the elements; the analysis must admit what
 * node:vm evaluates, and an element read on a represented TypedArray is a
 * number or undefined, not an unknown. */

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

const constructions=['new Uint8Array(2)','new Float64Array([1.5, 2])','new BigInt64Array(2)','new Int8Array(new ArrayBuffer(4), 1)','new (class extends Uint16Array {})(2)'];
const writes=['','t[0] = "7";','t[1] = 3;','t.foo = "x";'];
const observations=[
 'typeof t[0]','typeof t["1"]','typeof t[5]','typeof t["-0"]','typeof t[1.5]','String(t[0])','typeof t[i]','typeof t.foo',
 '(Object.getOwnPropertyDescriptor(t, "0") ? "d" : "n")','typeof Reflect.get(t, 0)','(0 in t) + ""','t.hasOwnProperty("1") + ""',
 'Object.keys(t).join()','JSON.stringify(t)','(function () { var k = ""; for (var p in t) k += p; return k; })()','[...t].join()',
 'Reflect.has(t, 5) + ""','Object.entries(t).join()','t.join()','typeof t.at(0)','Object.getOwnPropertyNames(t).length + ""',
];
const run=(construction:string,written:string,observed:string)=>`var t = ${construction}, i = 1;\n${written}\neval(${observed} + ";");\n`;

test('every observation of a TypedArray element is admitted',()=>{
 let observed=0;
 for(const construction of constructions)for(const written of writes)for(const observation of observations){
  const source=run(construction,written,observation),expected=oracle(source);
  if(expected===null)continue;observed++;
  const admitted=choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected)}).toEqual({source,expected,admitted:true});
 }
 expect(observed).toBeGreaterThan(constructions.length*writes.length*observations.length*3/4);
},900_000);

test('an element read is a number or undefined',()=>{
 for(const construction of ['new Uint8Array(2)','new Float32Array([1, 2])','new Int8Array(new ArrayBuffer(4), 1)'])for(const key of ['0','"1"','9']){
  const source=run(construction,'',`typeof t[${key}]`),admitted=choices(source);
  expect({source,proven:admitted!==null,extra:(admitted??[]).filter(choice=>choice!=='number;'&&choice!=='undefined;')}).toEqual({source,proven:true,extra:[]});
 }
},300_000);
