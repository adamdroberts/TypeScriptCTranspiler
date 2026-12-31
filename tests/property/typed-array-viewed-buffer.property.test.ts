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

/* The fresh ArrayBuffer is one abstract allocation per construction site,
 * like the TypedArray itself. A construction that a replayed call handles
 * again (a per-actual context, a return projection) must not allocate
 * another abstract buffer each time: that buffer flows back as an actual,
 * the call is replayed for it, and the analysis never converges. Folding
 * buffers through one constructing function must stay exact, and two
 * constructions at one site must still give distinct buffers. */
const folds=(count:number,convert:boolean)=>{
 const names=['Int8Array','Uint8Array','Uint8ClampedArray'];
 const ctors=Array.from({length:count},(_,index)=>names[index%names.length]).join(', ');
 return `function mk(TA, v) { ${convert?'var n = Number(v); ':''}return new TA(v).buffer; }\nvar ctors = [${ctors}];\nvar b = 1;\nfor (var i = 0; i < ctors.length; i++) b = mk(ctors[i], b);\nvar s = "a;"; eval(s);\n`;
};
test('buffers folded through one construction site stay exact',()=>{
 for(const convert of [false,true])for(const count of [1,2,4,40]){
  const source=folds(count,convert);
  expect({source,expected:oracle(source)}).toEqual({source,expected:'a;'});
  expect({source,admitted:choices(source)}).toEqual({source,admitted:['a;']});
 }
 const identity='function mk() { return new Uint8Array(2).buffer; }\nvar x = mk(), y = mk();\neval(String(x === y) + ";");\n';
 expect(oracle(identity)).toBe('false;');
 const admitted=choices(identity);
 expect({identity,admitted:admitted===null||admitted.includes('false;')}).toEqual({identity,admitted:true});
},900_000);
