import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* The runtime's global object is an ordinary object whose [[Prototype]] is
 * %Object.prototype% (the implementation-defined choice of ES2026 19; the
 * runtime builds it with tsc_object_new) and that has no @@toStringTag. So
 * with the runtime host, which closes the global object to the names the
 * runtime and the program define, Object.prototype.toString of it is
 * "[object Object]" (20.1.3.6: builtinTag "Object"), and ToString of it
 * reaches that method through %Object.prototype% (7.1.1.1). A program that
 * gives the global object its own toString, valueOf, @@toPrimitive or
 * @@toStringTag is read through it. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
/* Node's vm global has its own prototype chain and @@toStringTag, so the
 * oracle is a plain object standing in for the global object. */
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 try{vm.runInContext(`var __global = {};\n${source.replaceAll('globalThis','__global')}`,context);}catch{return null;}
 return typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source),{host:'runtime'})[0]?.choices??null;

test('the global object converts as an ordinary object',()=>{
 const setups=['','globalThis[Symbol.toStringTag] = "G";','globalThis.toString = function () { return "t"; };','globalThis.valueOf = function () { return "v"; };','globalThis[Symbol.toPrimitive] = function (hint) { return hint; };'];
 const observations=['Object.prototype.toString.call(globalThis)','String(globalThis)','"" + globalThis','`${globalThis}`','globalThis.toString()'];
 for(const setup of setups)for(const observe of observations){
  const text=`${setup}${setup?'\n':''}eval(${observe} + ";");\n`;
  const expected=oracle(text);
  if(expected===null)continue;
  expect({text,admitted:choices(text)}).toEqual({text,admitted:[expected]});
 }
},900_000);
