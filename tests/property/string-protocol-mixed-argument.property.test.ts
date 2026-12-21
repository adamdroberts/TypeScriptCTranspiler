import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* String.prototype.match, matchAll, search, replace and split read GetMethod
 * of their argument only when it is neither undefined nor null (ES2026
 * 22.1.3.13 step 2 and siblings): an Object's @@-method is called, while a
 * primitive (and an Object without one) is converted and handed to a new
 * RegExp or used as a String. An argument that may be either an Object or a
 * primitive (a conditional, or a variable assigned in a loop) takes each path
 * for its own values, so the result is the union of the two, not unknown.
 *
 * Generated: every method crossed with every pair of argument kinds (a RegExp
 * literal, undefined, null, a String, a Number, an object whose @@-method
 * writes the observed global, an object converted by toString). Each program
 * observes `typeof` of the result and the global; the proposed choices are
 * finite and contain Node 26's. A stress program dispatches 256 mixed calls. */

const METHODS=['match','matchAll','search','replace','split'];
const SYMBOLS:Record<string,string>={match:'Symbol.match',matchAll:'Symbol.matchAll',search:'Symbol.search',replace:'Symbol.replace',split:'Symbol.split'};
const KINDS=(method:string)=>['/a/g','undefined','null','"a"','1',`{[${SYMBOLS[method]}](){log="h";return "r"}}`,'{toString(){return "a"}}'];
const P=`eval("print('"+w+log+"')");`;
const program=(method:string,first:string,second:string)=>`var w="1",log="";var arg=print.length>=0?${first}:${second};try{w+=":"+typeof "ab".${method}(arg,"x")}catch(e){w+=":"+e.name}${P}`;

function proposed(source:string):readonly string[]|null {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 const calls=sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]});
 return calls[0]?.choices??null;
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
// Node runs each program twice, once per side of the conditional.
function evaluated(sources:readonly string[]):string[][] {
 const driver='const vm=require("vm"),sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];for(const length of [0,1]){const print=function(value){seen.push("print(\'"+value+"\')")};Object.defineProperty(print,"length",{value:length?0:-1});vm.runInNewContext(source,{print});}return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}

test('a String method with an Object-or-primitive argument takes both paths',()=>{
 const cases:string[]=[];
 for(const method of METHODS){const kinds=KINDS(method);for(const [i,first] of kinds.entries())for(const second of kinds.slice(i+1))cases.push(program(method,first,second));}
 const actual=evaluated(cases);
 for(const [index,source] of cases.entries()){
  const choices=proposed(source);
  expect({source,finite:choices!==null}).toEqual({source,finite:true});
  expect({source,missing:actual[index]!.filter(value=>!choices!.includes(value))}).toEqual({source,missing:[]});
 }
},600_000);

test('a RegExp-or-undefined loop variable keeps a typed match result',()=>{
 expect(proposed(`var w,log="";for(var p of [1]){var re=/a/;var m="a".match(re);}w=typeof m;${P}`)).toEqual(["print('undefined')","print('object')"]);
},120_000);

test('256 mixed-argument dispatches stay finite in bounded time',()=>{
 const calls=Array.from({length:256},(_,k)=>{const method=METHODS[k%METHODS.length]!,kinds=KINDS(method);return `arg=print.length>=0?${kinds[k%kinds.length]}:${kinds[(k+3)%kinds.length]};try{w=typeof "ab".${method}(arg,"x")}catch(e){w=e.name}`;}).join('');
 const started=performance.now(),choices=proposed(`var w="1",log="",arg;${calls}${P}`);
 expect(choices).not.toBeNull();
 expect(performance.now()-started).toBeLessThan(60_000);
},300_000);
