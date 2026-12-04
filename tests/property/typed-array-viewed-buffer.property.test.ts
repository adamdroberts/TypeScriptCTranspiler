import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* get %TypedArray%.prototype.buffer returns the view's [[ViewedArrayBuffer]]
 * (ES2026 23.2.3.2): the ArrayBuffer or SharedArrayBuffer the construction
 * was given (InitializeTypedArrayFromArrayBuffer), otherwise the fresh
 * ArrayBuffer it allocated, an ordinary ArrayBuffer instance. Constructions
 * cross every source of the buffer with observations of its identity, kind,
 * members and a program write through it; the analysis must admit what
 * node:vm evaluates, and a member call on a fresh buffer must not mutate an
 * unrelated program array. */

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

const constructions=['new Uint8Array(4)','new Uint8Array([1, 2])','new Uint8Array(b)','new Int8Array(b, 1)','new Uint16Array(s)','new Float64Array(new Uint8Array(2))','new (class extends Uint8Array {})(b)','new Uint8Array({length: 1, 0: 3})'];
const observations=['String(t.buffer === b)','String(t.buffer === s)','typeof t.buffer','String(t.buffer.byteLength)','String(Object.getPrototypeOf(t.buffer) === ArrayBuffer.prototype)',
 'String(t.buffer instanceof SharedArrayBuffer)','(t.buffer.mark = "m", String(b.mark))','(t.buffer.mark = "m", String(t.buffer.mark))','String(t.buffer === t.buffer)','String(t.buffer.slice(0) === t.buffer)'];

test('every observation of a viewed buffer is admitted',()=>{
 let observed=0,total=0;
 for(const construction of constructions)for(const observation of observations){
  total++;
  const source=`var b = new ArrayBuffer(8), s = new SharedArrayBuffer(8), t = ${construction};\neval(${observation} + ";");\n`,expected=oracle(source);
  if(expected===null)continue;observed++;
  const admitted=choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected)}).toEqual({source,expected,admitted:true});
 }
 expect(observed).toBe(total);
},900_000);

test('a member call on a fresh viewed buffer leaves program arrays exact',()=>{
 for(const construction of ['new Uint8Array(4)','new Uint8Array([1, 2])','new Float64Array(new Uint8Array(2))'])for(const call of ['t.buffer.slice(0)','t.buffer.resize(2)','t.buffer.transfer()']){
  const source=`var f = function () {}, a = [f], t = ${construction};\n[].concat(a);\ntry { ${call}; } catch (e) {}\neval(typeof a[0] + ";");\n`,admitted=choices(source);
  expect({source,admitted}).toEqual({source,admitted:['function;']});
 }
},300_000);
