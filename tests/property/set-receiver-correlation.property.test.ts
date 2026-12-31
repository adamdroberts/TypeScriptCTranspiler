import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* OrdinarySet(O, P, V, Receiver) (ES2026 10.1.9.2) with Receiver = O, as an
 * assignment `x.k = v` performs it: the receiver whose own property is
 * defined is the object the walk started from. When one base cell holds an
 * ordinary object and an object whose walk finds a getter-only accessor or
 * a non-writable data property, the store reaches only the ordinary one:
 * the protected object never holds the stored value. Reflect.set with a
 * distinct receiver still defines on that receiver. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 try{vm.runInContext(source,context);}catch{}
 return typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source))[0]?.choices??null;

/* Each protected object rejects [[Set]] of its key without defining it. */
const protectedObjects:readonly {name:string;setup:string;value:string;key:string}[]=[
 {name:'inherited getter',setup:'var p = {get k() { return 1; }}; var q = Object.create(p);',value:'q',key:'"k"'},
 {name:'inherited read-only data',setup:'var p = Object.defineProperty({}, "k", {value: 1, writable: false}); var q = Object.create(p);',value:'q',key:'"k"'},
 {name:'TypedArray constructor species',setup:'',value:'Int8Array',key:'Symbol.species'},
 {name:'Array species',setup:'',value:'Array',key:'Symbol.species'},
 {name:'Map species',setup:'',value:'Map',key:'Symbol.species'},
];
/* Ways one base cell comes to hold both objects. */
const merges:readonly ((o:string,q:string)=>string)[]=[
 (o,q)=>`for (var x of [${o}, ${q}]) x[K] = f;`,
 (o,q)=>`function put(x) { x[K] = f; }\nput(${o}); put(${q});`,
 (o,q)=>`var x = [${o}].concat([${q}])[1]; x[K] = f;\nvar y = ${o}; y[K] = f;`,
];

/* Merging an ordinary object into the base adds no answer to what the
 * assignment to the protected object alone admits; where the walk already
 * proves the rejection (an inherited getter-only accessor, a concrete
 * TypedArray constructor's inherited @@species) the answer is exact. */
const exact=new Set(['inherited getter','TypedArray constructor species']);
test('an assignment defines only on receivers whose own walk stores',()=>{
 for(const target of protectedObjects)for(const [kind,observed] of [['own',`Object.prototype.hasOwnProperty.call(${target.value}, K)`],['value',`${target.value}[K] === f`]] as const){
  const observe=`\neval(String(${observed}) + ";");\n`;
  const prelude=`${target.setup}\nvar f = function () {};\nvar o = {};\nvar K = ${target.key};\n`;
  const aloneSource=`${prelude}${target.value}[K] = f;${observe}`,alone=choices(aloneSource);
  if(kind==='own'&&exact.has(target.name)){
   expect({target:target.name,expected:oracle(aloneSource)}).toEqual({target:target.name,expected:'false;'});
   expect({target:target.name,alone}).toEqual({target:target.name,alone:['false;']});
  }
  for(const [index,merge] of merges.entries()){
   const source=`${prelude}${merge('o',target.value)}${observe}`;
   expect({target:target.name,kind,index,expected:oracle(source)}).toEqual({target:target.name,kind,index,expected:oracle(aloneSource)});
   const admitted=choices(source);
   expect({target:target.name,kind,index,admitted:admitted&&[...admitted].sort()}).toEqual({target:target.name,kind,index,admitted:alone&&[...alone].sort()});
  }
 }
},900_000);

test('the ordinary receiver still receives the store',()=>{
 for(const target of protectedObjects)for(const [index,merge] of merges.entries()){
  const source=`${target.setup}\nvar f = function () {};\nvar o = {};\nvar K = ${target.key};\n${merge('o',target.value)}\neval(String(o[K] === f) + ";");\n`;
  expect({target:target.name,index,expected:oracle(source)}).toEqual({target:target.name,index,expected:'true;'});
  const admitted=choices(source);
  expect({target:target.name,index,admitted:admitted===null||admitted.includes('true;')}).toEqual({target:target.name,index,admitted:true});
 }
},900_000);

test('Reflect.set with a distinct receiver defines on that receiver',()=>{
 for(const target of protectedObjects.filter(target=>target.value==='q')){
  const source=`${target.setup}\nvar f = function () {};\nvar o = {};\nvar r = {};\nvar K = ${target.key};\nfor (var x of [o, ${target.value}]) Reflect.set(o, K, f, x === o ? r : r);\neval(String(r[K] === f) + ";");\n`;
  expect({target:target.name,expected:oracle(source)}).toEqual({target:target.name,expected:'true;'});
  const admitted=choices(source);
  expect({target:target.name,admitted:admitted===null||admitted.includes('true;')}).toEqual({target:target.name,admitted:true});
 }
},900_000);
