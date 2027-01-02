import {afterAll,beforeAll,expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import {existsSync,readFileSync} from 'node:fs';
import {join} from 'node:path';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {defaultCacheRoot} from '../test262/model';

/** A Proxy's [[DefineOwnProperty]] passes its defineProperty trap
 * FromPropertyDescriptor(Desc) (ES2026 10.5.6 step 8): a fresh ordinary
 * object holding exactly the fields Desc has. Reflect.defineProperty and
 * Object.defineProperty take Desc from ToPropertyDescriptor(Attributes)
 * (28.1.3, 20.1.2.4), so the trap's object has the fields the attributes
 * object has, with their values. Reflect.set on an ordinary target reaches a
 * Proxy receiver through OrdinarySetWithOwnDescriptor (10.1.9.2 steps
 * 2.c-e): the receiver's [[DefineOwnProperty]] gets { [[Value]]: V } when it
 * already has the property, and otherwise CreateDataProperty's full data
 * descriptor with V.
 *
 * Generated programs cross attribute objects and receivers with those calls.
 * Each trap lists its descriptor's keys through for-in into eval, and the
 * proposals must equal Node 26's keys exactly, except that a receiver which
 * already has the property may also list the data attributes. Before this change the trap a
 * native invokes received a descriptor with every field, whose values were
 * unknown. So the Test262 harness's assert.deepEqual over that descriptor (as
 * in staging/sm/Reflect/set.js) did not converge: the second test checks it
 * resolves with the pinned harness. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):unknown[][] {
 const driver='const vm=require("vm");const sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source,{eval:value=>{seen.push(value);}});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}

// Before this change the harness comparison does not converge: a bounded
// budget keeps that failure short.
let budget:string|undefined;
beforeAll(()=>{budget=process.env.TSC2C_SOURCE_ANALYSIS_BUDGET;process.env.TSC2C_SOURCE_ANALYSIS_BUDGET='3000000';});
afterAll(()=>{if(budget===undefined)delete process.env.TSC2C_SOURCE_ANALYSIS_BUDGET;else process.env.TSC2C_SOURCE_ANALYSIS_BUDGET=budget;});

const TRAP='var p=new Proxy({},{defineProperty(t,k,d){for(const x in d)eval(x+";");return true;}});';
const ATTRIBUTES=['{value:5}','{get(){return 1;}}','{set(v){}}','{enumerable:true}','{value:1,writable:false,configurable:true}','{}','{get:undefined,set:undefined,enumerable:false,configurable:true}'];

test('a native passes a Proxy defineProperty trap exactly the descriptor fields it defines',()=>{
 const sources=[
  ...ATTRIBUTES.map(attributes=>`${TRAP}Reflect.defineProperty(p,"prop",${attributes});`),
  ...ATTRIBUTES.map(attributes=>`${TRAP}Object.defineProperty(p,"prop",${attributes});`),
  // No own property on the receiver: CreateDataProperty's descriptor.
  `${TRAP}Reflect.set({},"prop",5,p);`,
 ];
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const found=proposed(source)[0]??[];
  expect({source,found:found&&[...new Set(found)].sort()}).toEqual({source,found:[...new Set(actuals[index]!.map(String))].sort()});
 }
 // The receiver has the property, so its trap gets { [[Value]]: V }. The
 // store does not correlate the descriptor with the getOwnPropertyDescriptor
 // trap's result, so the data attributes may also be listed; nothing else.
 const existing='var p=new Proxy({},{getOwnPropertyDescriptor(){return {value:7,writable:true,enumerable:false,configurable:true};},defineProperty(t,k,d){for(const x in d)eval(x+";");return true;}});Reflect.set({},"prop",4,p);';
 const found=proposed(existing)[0]??null,domain=['value;','writable;','enumerable;','configurable;'];
 expect({found:found===null?'unresolved':{missing:evaluated([existing])[0]!.map(String).filter(value=>!found.includes(value)),outside:found.filter(value=>!domain.includes(value))}}).toEqual({found:{missing:[],outside:[]}});
});

const harness=join(defaultCacheRoot,'test262','harness');
const present=existsSync(join(harness,'deepEqual.js'));

test.skipIf(!present)('the harness compares the descriptor a native passes a defineProperty trap',()=>{
 const read=(name:string)=>readFileSync(join(harness,name),'utf8');
 const prelude=[read('assert.js'),read('sta.js'),read('deepEqual.js')].join('\n');
 const trap=(expected:string)=>`var p=new Proxy({},{defineProperty(t,k,d){var s=assert.deepEqual._compare(d,${expected})?"t;":"f;";eval(s);return true;}});`;
 for(const program of [`${trap('{value:5}')}Reflect.defineProperty(p,"prop",{value:5});`,`${trap('{value:5,writable:true,enumerable:true,configurable:true}')}Reflect.set({},"prop",5,p);`]){
  const found=proposed(prelude+'\n'+program)[0]??null;
  expect({program,found:found===null?'unresolved':{includesNode:found.includes('t;'),outside:found.filter(value=>value!=='t;'&&value!=='f;')}}).toEqual({program,found:{includesNode:true,outside:[]}});
 }
},300_000);
