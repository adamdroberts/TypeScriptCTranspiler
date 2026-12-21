import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A native's mutation of the objects that reached a native (native origins:
 * an Array.prototype method or Array.isArray applied to a native value)
 * stores native values or program values that escaped to a native; it runs
 * no unknown code. Object.getOwnPropertyDescriptor of an ordinary owner whose
 * shape only such a mutation changed still runs no code ([[GetOwnProperty]],
 * ES2026 10.1.5): its result is the represented descriptor, a native
 * member's descriptor, or undefined (a native may have deleted the key), so
 * converting its attributes is no opaque effect.
 *
 * Generated: a mutation (none, a callback passed to map over a match result
 * inside a loop, Array.isArray in a recursive helper) crossed with a target
 * (%RegExp.prototype%[@@match], %Array.prototype%.map,
 * %String.prototype%.match, an own and a missing key of a program object)
 * and an observed attribute. Every program's literal eval is proposed with a
 * finite choice list that contains what Node 26 evaluates. A stress program
 * reads 256 descriptors after the mutation in bounded time. */

const MUTATIONS=[
 '',
 'function f(v){if(Array.isArray(v))v.map(f)}for(var i=0;i<1;i++){var re=/(?:)/;f("".match(re))}',
 'function g(v){return Array.isArray(v)?v.map(g).join("|"):String(v)}for(var j=0;j<2;j++){var hit="ab".match(/a/);g(hit);g([hit])}',
];
const TARGETS=['RegExp.prototype,Symbol.match','Array.prototype,"map"','String.prototype,"match"','o,"a"','o,"zz"'];
const READS=['d.writable','d.enumerable','d.configurable','typeof d.value','typeof d.get'];
const P=`eval("print('"+w+"')");`;
const source=(mutation:string,target:string,read:string)=>`var o={a:1};${mutation}var d=Object.getOwnPropertyDescriptor(${target});var w=d===undefined?"u":""+${read};${P}`;

function proposed(text:string):readonly string[]|null {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,text,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?text:undefined;host.fileExists=file=>file===name;
 const calls=sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]});
 expect(calls.length).toBe(1);
 return calls[0]!.choices;
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):string[][] {
 const driver='const vm=require("vm"),sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source,{print:value=>seen.push("print(\'"+value+"\')")});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}

test('a descriptor read after a native mutation is finite and sound',()=>{
 const cases=MUTATIONS.flatMap(mutation=>TARGETS.flatMap(target=>READS.map(read=>source(mutation,target,read))));
 const actual=evaluated(cases);
 for(const [index,text] of cases.entries()){
  const choices=proposed(text);
  expect({text,finite:choices!==null}).toEqual({text,finite:true});
  expect({text,missing:actual[index]!.filter(value=>!choices!.includes(value))}).toEqual({text,missing:[]});
 }
},600_000);

test('256 descriptor reads after a native mutation stay finite in bounded time',()=>{
 const reads=Array.from({length:256},(_,k)=>`d=Object.getOwnPropertyDescriptor(${TARGETS[k%TARGETS.length]});w=d===undefined?"u":""+${READS[k%READS.length]};`).join('');
 const started=performance.now(),choices=proposed(`var o={a:1};${MUTATIONS[1]}var d,w="";${reads}${P}`);
 expect(choices).not.toBeNull();
 expect(performance.now()-started).toBeLessThan(60_000);
},300_000);
