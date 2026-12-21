import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Every RegExp.prototype method checks its receiver before it converts an
 * argument (ES2026 22.2.6: `If R is not an Object, throw a TypeError`, or
 * RequireInternalSlot for exec and compile). A primitive receiver therefore
 * throws without running the argument's toString: the program's later eval
 * of a literal global stays exact. An Object receiver converts the argument,
 * so a writing toString is listed (sound against Node).
 *
 * Generated: each method (exec, test, toString, compile, @@match, @@matchAll,
 * @@replace, @@search, @@split) against each receiver kind (undefined,
 * null, Boolean, Number, String, Symbol, BigInt, a RegExp, an object
 * literal), called through Function.prototype.call. A stress program makes
 * 256 such calls on primitive receivers and stays exact. */

const METHODS=['"exec"','"test"','"toString"','"compile"','Symbol.match','Symbol.matchAll','Symbol.replace','Symbol.search','Symbol.split'];
const PRIMITIVES=['undefined','null','true','1','"s"','Symbol()','1n'];
const OBJECTS=['/a/','{}'];
const P=`eval("print('"+w+"')");`;
const call=(method:string,receiver:string)=>`try{RegExp.prototype[${method}].call(${receiver},{toString(){w+='2';return 'a'}},'b')}catch(e){}`;

function proposed(source:string):readonly string[]|null {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 const calls=sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]});
 return calls[0]?.choices??null;
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):string[][] {
 const driver='const vm=require("vm"),sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source,{print:value=>seen.push("print(\'"+value+"\')")});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}

test('a primitive receiver throws before any argument is converted',()=>{
 const cases=METHODS.flatMap(method=>[...PRIMITIVES,...OBJECTS].map(receiver=>({source:`var w='1';${call(method,receiver)}${P}`,primitive:PRIMITIVES.includes(receiver)})));
 const actual=evaluated(cases.map(entry=>entry.source));
 for(const [index,{source,primitive}] of cases.entries()){
  const choices=proposed(source);
  if(primitive){
   expect({source,actual:actual[index]}).toEqual({source,actual:["print('1')"]});
   expect({source,choices}).toEqual({source,choices:["print('1')"]});
  }else expect({source,missing:choices===null?[]:actual[index]!.filter(value=>!choices.includes(value))}).toEqual({source,missing:[]});
 }
 // An Object receiver converts the argument for at least one method.
 expect(cases.some((entry,index)=>!entry.primitive&&actual[index]![0]!=="print('1')")).toBe(true);
},600_000);

test('256 primitive-receiver calls stay exact in bounded time',()=>{
 const source=`var w='1';${Array.from({length:256},(_,k)=>call(METHODS[k%METHODS.length]!,PRIMITIVES[k%PRIMITIVES.length]!)).join('')}${P}`;
 const started=performance.now(),choices=proposed(source);
 expect(choices).toEqual(["print('1')"]);
 expect(performance.now()-started).toBeLessThan(60_000);
},300_000);
