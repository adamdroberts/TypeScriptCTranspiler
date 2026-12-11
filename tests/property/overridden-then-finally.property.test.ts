import {nodeReferenceSync} from './node-reference';
import {expect,test} from 'bun:test';
import ts from 'typescript';
import {setSourceAnalysisWarningWriter,sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Promise.prototype.finally (ES2026 27.2.5.3) calls Invoke(promise, "then",
 * thenFinally, catchFinally); thenFinally calls Invoke(PromiseResolve(C,
 * result), "then", valueThunk). A program then that forwards to %then% is one
 * function for every promise, so it re-enters the same reaction with each
 * promise that finally, a reaction or a handler's Promise.resolve allocates.
 * The analysis must close under a small cell budget (one finally forward per
 * site and state, a bounded input set per Promise.resolve site) and stay
 * sound: an eval site proposes what Node evaluates or stays unknown. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function proposed(source:string):(readonly string[]|null)[] {
 return sourceEvaluationInvocations(program(source),{host:'test262',roots:['source.js']}).filter(call=>call.node.getText().startsWith('eval(')).map(call=>call.choices);
}
function actual(source:string):string[] {
 const node=nodeReferenceSync(['node','-e',`globalThis.print=()=>{};const seen=[];const eval=s=>{seen.push(String(s));};${source};setTimeout(()=>process.stdout.write(JSON.stringify(seen)),0);`],{stdout:'pipe',stderr:'pipe',timeout:60000});
 expect({code:node.exitCode,stderr:node.stderr.toString()}).toEqual({code:0,stderr:''});
 return JSON.parse(node.stdout.toString());
}

const SOURCE_CELLS='300000';
function bounded(source:string):(readonly string[]|null)[] {
 const previous=process.env.TSC2C_SOURCE_ANALYSIS_CELLS,warnings:string[]=[];process.env.TSC2C_SOURCE_ANALYSIS_CELLS=SOURCE_CELLS;setSourceAnalysisWarningWriter(text=>warnings.push(text));
 try{const choices=proposed(source);expect({source,warnings}).toEqual({source,warnings:[]});return choices;}
 finally{setSourceAnalysisWarningWriter(undefined);if(previous===undefined)delete process.env.TSC2C_SOURCE_ANALYSIS_CELLS;else process.env.TSC2C_SOURCE_ANALYSIS_CELLS=previous;}
}
function sound(source:string,expected:readonly string[],choices:readonly (readonly string[]|null)[]):void {
 expect(choices.length).toBeGreaterThan(0);
 for(const value of expected)expect({source,value,sound:choices.some(choice=>choice===null||choice.includes(value))}).toEqual({source,value,sound:true});
}

// How Promise.prototype.then is replaced.
const overrides=[
 'var then=Promise.prototype.then;Promise.prototype.then=function(a,b){return then.call(this,a,b);};',
 'var then=Promise.prototype.then;Promise.prototype.then=function(a,b){var p=then.call(this,a,b);return p;};',
 'var calls=[],then=Promise.prototype.then;Promise.prototype.then=function(a,b){calls.push(this);return then.apply(this,[a,b]);};',
];
// Which constructor builds the promises.
const constructors=['var C=Promise;','class C extends Promise{}','class C extends Promise{constructor(e){super(e);}}'];
// How finally, its handler and the following reactions combine.
const uses=[
 'C.resolve("1;").finally(()=>{}).then(s=>eval(s));',
 'C.reject("2;").finally(()=>{}).catch(s=>eval(s));',
 'C.resolve("3;").finally(()=>C.resolve(0)).then(s=>eval(s));',
 'C.resolve(0).finally(()=>{}).then(()=>"4;").then(s=>eval(s));',
 'C.resolve("5;").finally(()=>{}).finally(()=>{}).then(s=>eval(s));',
 'C.resolve("6;").then(x=>C.resolve(x)).then(s=>eval(s));',
 'C.resolve("7;").then(x=>Promise.resolve(x)).finally(()=>C.resolve(0)).then(s=>eval(s));',
];

test('finally through an overridden then reaches a fixpoint',()=>{
 for(const override of overrides)for(const constructor of constructors)for(const use of uses){
  const source=override+constructor+use,expected=actual(source),choices=bounded(source);
  expect(expected.length).toBeGreaterThan(0);
  sound(source,expected,choices);
 }
},1_200_000);

test('sixty-four chained reactions through an overridden then',()=>{
 let source=overrides[0]+'class C extends Promise{}var p=C.resolve("8;");';
 for(let index=0;index<64;index++)source+=['p=p.finally(()=>{});','p=p.finally(()=>C.resolve(0));','p=p.then(x=>Promise.resolve(x));','p=p.then(x=>x);'][index%4];
 source+='p.then(s=>eval(s));';
 const expected=actual(source),choices=bounded(source);
 expect(expected).toEqual(['8;']);
 sound(source,expected,choices);
},600_000);
