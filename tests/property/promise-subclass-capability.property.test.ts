import {nodeReferenceSync} from './node-reference';
import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A class deriving %Promise% constructs the promise its super() creates:
 * super() binds it as this (ES2026 13.3.7.1 step 6) and the construct result
 * is that binding (10.2.2 step 12). NewPromiseCapability(C) for such a class
 * (C.resolve, C.reject, a reaction whose species is C) therefore settles a
 * promise the reaction reads. Every generated program's eval sites must be
 * proven and propose the source the program evaluates (Node computes it). */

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

// How the class is declared.
const classes=[
 'class D extends Promise{}',
 'class D extends Promise{constructor(e){super(e);}}',
 'class D extends Promise{constructor(e){super(e);this.k="x";}}',
 'class D extends Promise{constructor(e){super((a,b)=>e(a,b));}}',
 'class D extends Promise{constructor(e){super(e);return this;}}',
 'class B extends Promise{}class D extends B{constructor(e){super(e);}}',
];
// How a promise of D settles and reaches a callback.
const uses=[
 'D.resolve("1;").then(s=>eval(s));',
 'D.reject("2;").catch(s=>eval(s));',
 'new D(r=>r("3;")).then(s=>s).then(s=>eval(s));',
 'Promise.prototype.then.call(D.resolve("4;"),s=>eval(s));',
 'D.resolve("5;").finally(()=>{}).then(s=>eval(s));',
];

test('a Promise subclass settles the promise its capability constructs',()=>{
 for(const declaration of classes)for(const use of uses){
  const source=declaration+use,expected=actual(source),choices=proposed(source);
  expect(expected.length).toBeGreaterThan(0);
  // Each eval site is proven (no unknown source) and proposes what runs.
  expect({source,unknown:choices.filter(choice=>choice===null).length}).toEqual({source,unknown:0});
  for(const value of expected)expect({source,value,proposed:choices.some(choice=>choice!.includes(value))}).toEqual({source,value,proposed:true});
 }
},600_000);

// Constructors that are no %Promise% subclass keep the capability's own
// rules: one that never calls the executor makes the static throw.
test('other class constructors keep NewPromiseCapability\'s checks',()=>{
 for(const source of [
  'class E{constructor(e){e(v=>eval(v),()=>{});}}Promise.resolve.call(E,"6;");',
  'class E{constructor(e){e(()=>{},v=>eval(v));}}Promise.reject.call(E,"7;");',
  'class E{constructor(e){}}try{Promise.resolve.call(E,"8;");}catch(error){eval(error instanceof TypeError?"9;":"10;");}',
 ]){
  const expected=actual(source),choices=proposed(source);
  for(const value of expected)expect({source,value,proposed:choices.some(choice=>choice===null||choice.includes(value))}).toEqual({source,value,proposed:true});
 }
},600_000);

test('a chain of sixty-four Promise subclasses',()=>{
 let source='class D0 extends Promise{constructor(e){super(e);}}';
 for(let index=1;index<64;index++)source+=`class D${index} extends D${index-1}{constructor(e){super(e);}}`;
 source+='D63.resolve("11;").then(s=>eval(s));';
 const expected=actual(source),choices=proposed(source);
 expect(expected).toEqual(['11;']);
 expect(choices).toEqual([['11;']]);
},600_000);
