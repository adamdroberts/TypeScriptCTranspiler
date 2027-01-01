import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* An instance of a class that extends a builtin is constructed by that
 * builtin (super() reaches the base's [[Construct]], ES2026 10.2.1.3 and
 * 15.7.14), so its [[Set]], [[DefineOwnProperty]] and [[Delete]] are the
 * builtin instance's: ordinary for Map, Set, ArrayBuffer, Error, Date,
 * RegExp and Object instances (10.1), Array's for an Array (10.4.2). None
 * of them runs code of its own. A write at a key the analysis cannot name,
 * inside a loop, therefore changes nothing but the instance, and a global
 * binding read afterwards (Float64Array) keeps its value. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({});context.eval=(text:unknown)=>{sources.push(text);};
 try{vm.runInContext(source,context);}catch{return null;}
 return sources.length===1&&typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source),{host:'runtime',roots:['source.js']})[0]?.choices??null;

const BASES:[string,string][]=[
 ['Map',''],['Set',''],['ArrayBuffer','8'],['Error','"m"'],['Date','0'],['RegExp','"a"'],['Array','2'],['Object',''],
 ['B','',],['F',''],
];
const WRITES=['o[k] = 1;','o.constructor = {};','Object.defineProperty(o, k, {value: 1, configurable: true});','delete o[k];'];

test('a write to a builtin subclass instance runs no code',()=>{
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 for(const [base,argument] of BASES)for(const write of WRITES){
  const text=`class B {}\nfunction F() {}\nclass M extends ${base} {}\nvar k = String(Math.random());\n`+
   `for (let i = 0; i < 1; i++) {\n  let o = new M(${argument});\n  ${write}\n  eval(\`\${Float64Array.name};\`);\n}\n`;
  const expected=oracle(text),admitted=choices(text);
  if(expected===null||admitted?.length!==1||admitted[0]!==expected)mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
},600_000);

/* A base the analysis cannot resolve keeps the write opaque: a class that
 * extends a Proxy of a builtin, or a value of unknown origin, still admits
 * the oracle's answer. */
test('an unresolved base still admits the answer',()=>{
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 for(const base of ['new Proxy(Map, {})','(Math.random() < 2 ? Map : Set)']){
  const text=`class M extends ${base} {}\nvar k = String(Math.random());\n`+
   `for (let i = 0; i < 1; i++) {\n  let o = new M();\n  o[k] = 1;\n  eval(\`\${Float64Array.name};\`);\n}\n`;
  const expected=oracle(text),admitted=choices(text);
  if(expected===null||admitted!==null&&!admitted.includes(expected))mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
},600_000);
