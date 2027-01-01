import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* SetIntegrityLevel (ES2026 7.3.15) changes only what later [[Set]],
 * [[DefineOwnProperty]] and [[Delete]] calls do: every store, definition
 * and deletion that ran before Object.freeze stays visible after it. The
 * analysis is flow-insensitive, so a freeze must not make an object's owner
 * immutable for the whole program: a store in a function called before the
 * freeze, or processed after the freeze was seen, still reaches later
 * reads. Generated programs place one effect before a freeze and read the
 * property after it; the value Node's engine evaluates must be among the
 * analysis's proposals. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 try{vm.runInContext(source,context);}catch{return null;}
 return typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source))[0]?.choices??null;
const covered=(text:string):void=>{
 const expected=oracle(text);
 expect({text,expected:expected!==null}).toEqual({text,expected:true});
 const admitted=choices(text);
 expect({text,covered:admitted===null||admitted.includes(expected!)}).toEqual({text,covered:true});
};

const effects:readonly string[]=[
 'o.k = "s";',
 'function f() { o.k = "s"; } f();',
 '(() => { o.k = "s"; })();',
 'Object.defineProperty(o, "k", {value: "s", writable: true, configurable: true});',
 'Reflect.set(o, "k", "s");',
 'Object.assign(o, {k: "s"});',
 'delete o.k;',
 'function g() { delete o.k; } g();',
 'for (var i = 0; i < 2; i++) o.k = "s" + i;',
];
const freezes:readonly string[]=['Object.freeze(o);','Object.seal(o);','Object.preventExtensions(o);','var h = Object.freeze; h(o);'];
const reads:readonly string[]=['String(o.k)','String("k" in o)','String(Object.keys(o).length)','String(Object.hasOwn(o, "k"))'];

test('effects before a freeze stay visible after it',()=>{
 for(const effect of effects)for(const freeze of freezes)for(const read of reads)
  covered(`var o = {k: "a"};\n${effect}\n${freeze}\neval(${read} + ";");\n`);
},900_000);

test('a store after the freeze is checked with the store before it',()=>{
 for(const effect of effects)for(const strict of [false,true])
  covered(`${strict?'"use strict";\n':''}var o = {k: "a"};\n${effect}\nObject.freeze(o);\nvar r = "t";\ntry { o.k = "late"; } catch (e) { r = e.constructor.name; }\neval(String(o.k) + r + ";");\n`);
},900_000);

test('a deep chain of stores before a freeze stays covered',()=>{
 const count=96;
 let text='var o = {k: "a"};\n';
 for(let index=0;index<count;index++)text+=`function f${index}() { o.k = "v${index}"; ${index+1<count?`f${index+1}();`:''} }\n`;
 text+='f0();\nObject.freeze(o);\neval(o.k + ";");\n';
 covered(text);
},900_000);
