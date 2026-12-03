import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Only a Proxy runs code in [[GetOwnProperty]] (ES2026 10.5.5); a builtin's
 * exotic instance (a TypedArray, 10.4.5.1) or a built-in prototype answers
 * without program code, so an own-property query on it throws at most that
 * builtin's own errors. Receivers cross every own-property query and key;
 * the analysis must admit what node:vm evaluates, and for a receiver that
 * is neither a Proxy nor unknown its choices are proven. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 vm.runInContext('var external = new Proxy({}, {getOwnPropertyDescriptor: function () { throw "9;"; }});',context);
 try{vm.runInContext(source,context);}catch{}
 return typeof sources[0]==='string'?sources[0]:null;
}

const receivers=[
 {value:'new Uint8Array(2)',known:true},{value:'new Float64Array([1])',known:true},{value:'Array.prototype',known:true},
 {value:'new Map()',known:true},{value:'[1]',known:true},
 {value:'new Proxy({}, {getOwnPropertyDescriptor: function () { throw "1;"; }})',known:false},{value:'external',known:false},
];
const queries=[
 (receiver:string,key:string)=>`Object.prototype.hasOwnProperty.call(${receiver}, ${key})`,
 (receiver:string,key:string)=>`Object.hasOwn(${receiver}, ${key})`,
 (receiver:string,key:string)=>`Object.getOwnPropertyDescriptor(${receiver}, ${key})`,
 (receiver:string,key:string)=>`Object.prototype.propertyIsEnumerable.call(${receiver}, ${key})`,
];
const keys=['"0"','"x"','"length"','Symbol.iterator'];

test('an own-property query throws program code only through a Proxy',()=>{
 let known=0;
 for(const receiver of receivers)for(const query of queries)for(const key of keys){
  const source=`var r = "0;";\ntry { ${query(receiver.value,key)}; } catch (e) { r = e; }\neval(r);\n`;
  const expected=oracle(source),choices=sourceEvaluationInvocations(program(source))[0]?.choices??null;
  if(expected!==null)expect({source,expected,admitted:choices===null||choices.includes(expected)}).toEqual({source,expected,admitted:true});
  if(receiver.known){known++;expect({source,proven:choices!==null}).toEqual({source,proven:true});}
 }
 expect(known).toBe(receivers.filter(receiver=>receiver.known).length*queries.length*keys.length);
},600_000);
