import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A function whose parameter selects the function it calls (a parameter read
 * by the callee expression, `table[key](...)`, `table[key].call(...)`, or by
 * a reflective call's function operand, Reflect.apply / Reflect.construct)
 * makes each invocation call what that invocation's arguments select
 * (ES2026 10.2.1 [[Call]]: one activation per invocation, its own argument
 * List). The analysis replays such calls per invocation, as it does for a
 * called parameter, instead of crossing every caller's key with every
 * caller's arguments.
 *
 * Generated programs cross the selecting call form with the wrapper's
 * definition and the order of its calls: one call selects the storing
 * method with "a;", another selects a method that stores nothing with
 * "p;". Node evaluates "a;", and the proposal must be exactly that. A
 * wrapper reached as an unknown value still covers node's evaluation, and
 * one wrapper over 256 keys stays exact. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
function evaluated(source:string):unknown[] {
 const seen:unknown[]=[];
 new Function('eval',source)((value:unknown)=>{seen.push(value);return undefined;});
 return seen;
}

const FORMS:readonly string[]=[
 'Reflect.apply(table[key], receiver, list)',
 'Reflect.construct(table[key], list)',
 'table[key].call(receiver, ...list)',
 'table[key].apply(receiver, list)',
 'table[key](...list)',
];
const TABLE='var table = {store: function (v) { s = v; }, keep: function (v) { return v; }};';
const wrappers=(form:string)=>[`function wrap(key, receiver, list) { return ${form}; }`,`const wrap = (key, receiver, list) => ${form};`];
const ORDERS:readonly string[][]=[
 ['wrap("store", null, ["a;"]);','wrap("keep", null, ["p;"]);'],
 ['wrap("keep", null, ["p;"]);','wrap("store", null, ["a;"]);'],
];

test('a parameter that selects the callee makes each invocation call its own selection',()=>{
 const results:{source:string;actual:unknown[];choices:(readonly string[]|null)[]}[]=[];
 for(const form of FORMS)for(const wrapper of wrappers(form))for(const order of ORDERS){
  const source=['var s = "a;";',TABLE,wrapper,...order,'eval(s);'].join('\n');
  results.push({source,actual:evaluated(source),choices:proposed(source)});
 }
 expect(results).toEqual(results.map(({source,actual})=>({source,actual,choices:[actual as string[]]})));
});

test('a wrapper reached only as an unknown value still covers what it calls',()=>{
 const results:{source:string;covered:boolean}[]=[];
 for(const form of FORMS){
  const source=['var s = "a;";',TABLE,wrappers(form)[0],'var w = [wrap][Math.floor(Math.random())];','w("keep", null, ["a;"]);','w("store", null, ["p;"]);','eval(s);'].join('\n');
  const actual=evaluated(source),choices=proposed(source);
  results.push({source,covered:choices.length===1&&(choices[0]===null||actual.every(value=>choices[0]!.includes(value as string)))});
 }
 expect(results).toEqual(results.map(({source})=>({source,covered:true})));
});

test('one wrapper selecting among 256 keys stays exact',()=>{
 const keys=Array.from({length:256},(_,index)=>'k'+index);
 const source=['var s = "a;";',`var table = {${keys.map((key,index)=>`${key}: function (v) { ${index===137?'s = v;':'return v;'} }`).join(', ')}};`,
  wrappers(FORMS[0]!)[0],...keys.map((key,index)=>`wrap("${key}", null, ["${index===137?'a;':'p'+index+';'}"]);`),'eval(s);'].join('\n');
 const started=performance.now(),choices=proposed(source),elapsed=performance.now()-started;
 expect({choices,fast:elapsed<20_000}).toEqual({choices:[evaluated(source) as string[]],fast:true});
});
