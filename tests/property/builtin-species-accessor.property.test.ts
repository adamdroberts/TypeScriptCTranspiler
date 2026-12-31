import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Every constructor with a species owns a getter-only @@species accessor
 * that returns its this value (ES2026 23.1.2.5 Array, 23.2.2.4 %TypedArray%,
 * 24.1.2.3 Map, 24.2.3.2 Set, 25.1.5.3 ArrayBuffer, 25.2.4.2
 * SharedArrayBuffer, 27.2.4.9 Promise, 22.2.5.2 RegExp). [[Set]] of
 * @@species on the constructor finds that accessor without a setter and
 * stores nothing (10.1.9.2 step 2.d-e), so a function assigned there is
 * never stored, read back or called. */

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

const constructors=['Array','Int8Array','Map','Set','ArrayBuffer','SharedArrayBuffer','Promise','RegExp'];
const stores=['C[Symbol.species] = f;','"use strict"; try { C[Symbol.species] = f; } catch (e) {}','Reflect.set(C, Symbol.species, f);'];

test('assigning a constructor\'s @@species stores nothing',()=>{
 for(const name of constructors)for(const store of stores){
  const source=`var s = "a;";\nvar C = ${name};\nvar f = function () { s = "b;"; };\n(function () { ${store} })();\ntry { C[Symbol.species](); } catch (e) {}\ntry { new C[Symbol.species](); } catch (e) {}\neval(s);\n`;
  expect({name,store,expected:oracle(source)}).toEqual({name,store,expected:'a;'});
  expect({name,store,admitted:choices(source)}).toEqual({name,store,admitted:['a;']});
 }
},900_000);

test('the @@species getter still answers its receiver',()=>{
 for(const name of constructors){
  const source=`var C = ${name};\nC[Symbol.species] = function () {};\neval(String(C[Symbol.species] === C) + ";");\n`;
  expect({name,expected:oracle(source)}).toEqual({name,expected:'true;'});
  const admitted=choices(source);
  expect({name,admitted:admitted===null||admitted.includes('true;')}).toEqual({name,admitted:true});
 }
},900_000);
