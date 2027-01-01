import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A builtin that converts, iterates or reads its Object arguments (ToIndex
 * in new ArrayBuffer, the iterable or array-like path of a TypedArray
 * constructor, an Error options bag, ToNumber in Number) runs only what its
 * arguments reach: program callables (their throws reach the handler) and
 * unknown code. It throws a native error or what that code throws, so a
 * catch sees exactly the program's thrown values unless unknown code is
 * reachable: an unknown argument, an unknown method on it, or a prototype
 * (an intrinsic one included, through an Array's chain) that unknown code
 * may have changed. node:vm's `external` is such code: it replaces
 * Object.prototype's conversion methods with ones throwing "9;". The
 * analysis must admit every String node:vm evaluates; without `external` in
 * the program its choices must be proven (not unknown). */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
// The first eval's argument when it is a String (eval returns any other value
// unevaluated), else null.
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 vm.runInContext('var external = function () { Object.prototype.valueOf = function () { throw "9;"; }; Object.prototype.toString = function () { throw "9;"; }; return {}; };',context);
 vm.runInContext(source,context);
 return typeof sources[0]==='string'?sources[0]:null;
}

// Date (ES2026 21.4.2.1) and the URI and escape functions (19.2.6, B.2.1)
// run only their arguments' conversions: Date called ignores them.
const builtins=['new ArrayBuffer(@)','new Uint8Array(@)','new Float64Array(@)','new Error("m", @)','Number(@)',
 'new Date(@)','new Date(@, 0)','Date(@)','encodeURI(@)','decodeURIComponent(@)','unescape(@)'];
// Arguments whose reachable code is the program's.
const programArguments=['{valueOf: function () { throw "1;"; }}','{get length() { throw "1;"; }}','{get cause() { throw "1;"; }}','[]','{}','[{valueOf: function () { throw "1;"; }}]'];
const programPrefixes=['','Object.prototype.valueOf = function () { throw "2;"; };','Array.prototype.toString = function () { throw "3;"; };'];
// Unknown code reachable from the argument, or run before it.
const unknownCases=[
 {prefix:'',argument:'external'},{prefix:'external();',argument:'{}'},{prefix:'external();',argument:'[]'},
 {prefix:'var o = {}; o.valueOf = external;',argument:'o'},{prefix:'',argument:'Object.create(external())'},
];

test('a builtin argument throws only what the code it reaches throws',()=>{
 let precise=0;
 const cases=[
  ...builtins.flatMap(builtin=>programPrefixes.flatMap(prefix=>programArguments.map(argument=>({builtin,prefix,argument,unknown:false})))),
  ...builtins.flatMap(builtin=>unknownCases.map(({prefix,argument})=>({builtin,prefix,argument,unknown:true}))),
 ];
 for(const {builtin,prefix,argument,unknown} of cases){
  const source=`var r = "0;";\n${prefix}\ntry { ${builtin.replace('@',()=>argument)}; } catch (e) { r = e; }\neval(r);\n`;
  const expected=oracle(source),choices=sourceEvaluationInvocations(program(source))[0]?.choices??null;
  if(expected!==null)expect({source,expected,admitted:choices===null||choices.includes(expected)}).toEqual({source,expected,admitted:true});
  if(!unknown){precise++;expect({source,proven:choices!==null}).toEqual({source,proven:true});}
 }
 expect(precise).toBe(builtins.length*programPrefixes.length*programArguments.length);
},600_000);

/* OrdinaryCreateFromConstructor and CreateDynamicFunction read a distinct
 * newTarget's "prototype" (GetPrototypeFromConstructor, ES2026 10.1.14):
 * a Proxy's get trap runs there and, when it returns a non-Object,
 * GetFunctionRealm (7.3.24) of a Proxy whose trap revoked it throws a
 * TypeError. The catch admits that object and nothing unknown code could
 * throw (the flow-insensitive analysis does not prove the Proxy revoked when
 * GetFunctionRealm runs, so the normal completion stays admitted). node:vm's
 * JavaScriptCore returns normally for some constructors, so the spec's
 * result is the expectation. */
test('a construct throws what GetPrototypeFromConstructor of its newTarget throws',()=>{
 const constructors=['Object','Array','Date','Map','Error','ArrayBuffer','Uint8Array','Function','function*(){}.constructor','async function(){}.constructor','async function*(){}.constructor'];
 const results=constructors.map(constructor=>{
  const source=`var C = ${constructor};\nvar {proxy: p, revoke} = Proxy.revocable(function(){}, { get(t, k, r) { if (k === "prototype") { revoke(); return undefined; } return Reflect.get(t, k, r); } });\nvar r = "0;";\ntry { Reflect.construct(C, [], p); } catch (e) { r = typeof e + ";"; }\neval(r);\n`;
  const choices=sourceEvaluationInvocations(program(source))[0]?.choices??null;
  return {constructor,admitted:!!choices?.includes('object;'),outside:choices?choices.filter(choice=>choice!=='object;'&&choice!=='0;'):null};
 });
 expect(results).toEqual(constructors.map(constructor=>({constructor,admitted:true,outside:[]})));
},600_000);
