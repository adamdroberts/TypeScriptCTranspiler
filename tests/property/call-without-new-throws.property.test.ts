import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Map, Set, WeakMap, WeakSet, WeakRef, FinalizationRegistry, ArrayBuffer,
 * SharedArrayBuffer, DataView, Promise, Iterator and every TypedArray
 * constructor throw a TypeError when called without new, before reading
 * any argument: NewTarget is undefined (ES2026 24.1.1.1, 24.2.2.1, 24.3.1.1,
 * 24.4.1.1, 26.1.1.1, 26.2.1.1, 25.1.4.1, 25.2.3.1, 25.3.2.1, 27.2.3.1,
 * 27.1.3.1, 23.2.5.1). Calls cross the ways to reach the constructor and
 * arguments whose conversion or iteration would run program code; the
 * analysis must admit what node:vm evaluates, and must not admit any
 * argument's code running. */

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

const constructors=['Map','Set','WeakMap','WeakSet','WeakRef','FinalizationRegistry','ArrayBuffer','SharedArrayBuffer','DataView','Promise','Iterator','Uint8Array','Float64Array','BigInt64Array'];
const calls=[(c:string)=>`${c}(o)`,(c:string)=>`${c}.call(undefined, o)`,(c:string)=>`Reflect.apply(${c}, undefined, [o])`,(c:string)=>`[${c}][0](o)`];
const argument='{valueOf: f, toString: f, [Symbol.iterator]: f, length: {valueOf: f}}';

test('calling a constructor that requires new throws a TypeError first',()=>{
 for(const constructor of constructors)for(const call of calls){
  const source=`var r = "0;", f = function () { r = "2;"; return 1; }, o = ${argument};\ntry { ${call(constructor)}; r = "n;"; } catch (e) { r = (r === "2;" ? "2" : "") + (e instanceof TypeError ? "t" : "o") + ";"; }\neval(r);\n`;
  const expected=oracle(source),admitted=choices(source);expect({source,expected}).toEqual({source,expected:'t;'});
  expect({source,proven:admitted!==null,admitted:!!admitted?.includes('t;'),ran:!!admitted?.some(choice=>choice.startsWith('2'))}).toEqual({source,proven:true,admitted:true,ran:false});
 }
},600_000);

test('the same constructors construct with new',()=>{
 for(const constructor of constructors.filter(name=>name!=='Iterator'&&name!=='Promise'&&name!=='DataView'&&name!=='WeakRef'&&name!=='FinalizationRegistry')){
  const source=`var r = "0;";\ntry { new ${constructor}(); r = "n;"; } catch (e) { r = "c;"; }\neval(r);\n`,expected=oracle(source),admitted=choices(source);
  expect({source,expected,admitted:admitted===null||(expected!==null&&admitted.includes(expected))}).toEqual({source,expected,admitted:true});
 }
},300_000);
