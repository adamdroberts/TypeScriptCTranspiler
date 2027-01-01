import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* No ECMA-262 constructor's [[Construct]] writes its arguments: a
 * TypedArray, Map, Set, Date, ArrayBuffer, Error or Array construction reads
 * its arguments, iterates them or calls what they hold. A constructor the
 * analysis holds only as a native value (here one WeakRef.prototype.deref
 * returns) is called with a program array; the analysis must admit what
 * node:vm evaluates, including what a callback or iterator the
 * construction runs writes, and must keep the array's elements exact when
 * nothing the program wrote runs. */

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

const constructors=['Uint8Array','Map','Set','Date','ArrayBuffer','Error','Array','Object','WeakSet'];
const constructions=[(c:string)=>`new (new WeakRef(${c}).deref())(a)`,(c:string)=>`Array.from.call(new WeakRef(${c}).deref(), a)`,(c:string)=>`Reflect.construct(new WeakRef(${c}).deref(), [a])`];
const arrays=['[f]','[[f, f]]','{0: f, length: 1}','(function () { var o = [f]; o[Symbol.iterator] = function () { a.touched = f; return [][Symbol.iterator](); }; return o; })()'];
const observations=['typeof a[0]','typeof a.touched','String(a.length)'];

test('a native construction admits every write the program can observe',()=>{
 let observed=0,total=0;
 for(const constructor of constructors)for(const construction of constructions)for(const array of arrays)for(const observation of observations){
  total++;
  const source=`var f = function () {}, a = ${array};\ntry { ${construction(constructor)}; } catch (e) {}\neval(${observation} + ";");\n`,expected=oracle(source);
  if(expected===null)continue;observed++;
  const admitted=choices(source);
  expect({source,expected,admitted:admitted===null||admitted.includes(expected)}).toEqual({source,expected,admitted:true});
 }
 expect(observed).toBe(total);
},900_000);

test('a native construction leaves a plain array argument exact',()=>{
 // Map, Set and WeakSet run the argument's iterator, a native call on it
 // (ES2026 24.1.1.1, 24.2.2.1, 24.4.1.1).
 for(const constructor of constructors.filter(name=>name!=='Map'&&name!=='Set'&&name!=='WeakSet'))for(const construction of constructions.slice(0,1)){
  const source=`var f = function () {}, a = [f];\ntry { ${construction(constructor)}; } catch (e) {}\neval(typeof a[0] + ";");\n`,admitted=choices(source);
  expect({source,admitted}).toEqual({source,admitted:['function;']});
 }
},300_000);
