import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {createEcmaSourceFile} from '../../src/ecmascript-source';

/* A read of a binding inside a branch, or after an `if` whose taken branch
 * cannot complete normally, has only the types the condition's outcome
 * admits. Conditions are generated over the binding: typeof tests (=== and
 * !==), `=== null`, `== null`, the binding's own truthiness, `!`, `&&` and
 * `||`, used inline or through a function declaration whose body is one
 * `return` of the condition on its parameter (that predicate is sometimes
 * replaced before the call, which must undo its refinement). The analysis
 * must admit what node:vm evaluates (soundness); where the condition is
 * false for every object and function, the object's toString source,
 * reached only through a conversion of an object, must not be a choice.
 * The predicate may also be declared in another Script of the same Realm,
 * as a Test262 harness function is: separately parsed Scripts are isolated
 * in the binder (src/program.ts), so the call names it only through the
 * shared global binding, possibly redeclared or replaced by a later Script. */

/** Scripts parsed and isolated as the compiler roots them: each its own
 * source unit, sharing only the Realm's global bindings. */
function scripts(sources:readonly string[]):{program:ts.Program;roots:string[]} {
 const options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},roots=sources.map((_,index)=>`/scripts/${index}.js`);
 const host=ts.createCompilerHost(options),text=new Map(roots.map((root,index)=>[root,sources[index]!]));
 host.getSourceFile=file=>{const source=text.get(file);if(source===undefined)return undefined;
  const unit=createEcmaSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS,'script');
  (unit as ts.SourceFile&{externalModuleIndicator?:ts.Node}).externalModuleIndicator??=unit;return unit;};
 host.readFile=file=>text.get(file);host.fileExists=file=>text.has(file);
 return {program:ts.createProgram(roots,options,host),roots};
}
function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}

let seed=0x2026;
const random=(bound:number):number=>{seed=(seed*1103515245+12345)>>>0;return seed%bound;};
const pick=<T,>(values:readonly T[]):T=>values[random(values.length)]!;
const leaves=(name:string):readonly string[]=>[
 ...['object','function','string','number','undefined','boolean'].flatMap(type=>[`typeof ${name} === "${type}"`,`typeof ${name} !== "${type}"`]),
 `${name} === null`,`${name} !== null`,`${name} == null`,`${name} != null`,`!${name}`,name];
function condition(name:string,depth:number):string {
 if(depth===0||random(3)===0)return pick(leaves(name));
 const form=random(3);
 if(form===0)return `!(${condition(name,depth-1)})`;
 return `(${condition(name,depth-1)}) ${form===1?'&&':'||'} (${condition(name,depth-1)})`;
}
// The guarded read converts the binding: an object yields its toString source.
const shapes=[
 (test:string)=>`if (${test}) return "" + x; return "other";`,
 (test:string)=>`if (${test}) return "other"; else return "" + x;`,
 (test:string)=>`if (${test}) return "other"; return "" + x;`,
 (test:string)=>`return (${test}) ? "" + x : "other";`,
 (test:string)=>`return (${test}) && "" + x || "other";`,
];
// The outcome under which each shape reaches its read.
const readWhen=[true,false,false,true,true];
const inputs=['o','fn','1','"s"','null','undefined','true','0'];

function oracle(source:string):string {
 const sources:string[]=[];
 vm.runInContext(source,vm.createContext({eval:(text:unknown)=>{sources.push(String(text));}}));
 return sources[0]!;
}

// Conditions that hold exactly for primitives, and their negations, under
// every shape and input; then generated conditions.
const primitiveTests=['!v || (typeof v !== "object" && typeof v !== "function")','v === null || typeof v !== "object" && typeof v !== "function"'];
const fixed=primitiveTests.flatMap(test=>[test,`!(${test})`]).flatMap(test=>shapes.flatMap((_,shape)=>[false,true].map(predicate=>({test,shape,predicate,input:pick(inputs),replaced:false}))));

test('a guard narrows the reads it controls to the types its outcome admits',()=>{
 let precise=0;
 for(let index=0;index<fixed.length+48;index++){
  const generated=index>=fixed.length,predicate0=random(2)===0;
  const {test,shape,input,predicate,replaced}=generated?{test:condition('v',2),shape:random(shapes.length),input:pick(inputs),predicate:predicate0,replaced:predicate0&&random(4)===0}:fixed[index]!;
  const guard=predicate?'p(x)':test.replaceAll(/\bv\b/g,'x');
  const source=`var o = {toString: function () { return "evil()"; }, valueOf: function () { return "evil()"; }};
var fn = function () {}; fn.toString = function () { return "evil()"; };
function p(v) { return ${test}; }
${replaced?'p = function () { return true; };':''}
function f(x) { ${shapes[shape]!(guard)} }
eval(f(${input}));
`;
  const expected=oracle(source),choices=sourceEvaluationInvocations(program(source))[0]?.choices??null;
  expect({source,admitted:choices===null||choices.includes(expected)}).toEqual({source,admitted:true});
  // The read happens only where the condition admits no object or function.
  const truthy=(value:unknown):boolean=>vm.runInNewContext(`(function (v) { return ${test}; })`)(value) as boolean;
  const excludesObjects=!replaced&&[{},function(){},[]].every(value=>truthy(value)!==readWhen[shape]);
  if(excludesObjects){precise++;expect({source,choices}).toEqual({source,choices:expect.not.arrayContaining(['evil()'])});}
 }
 expect(precise).toBeGreaterThan(0);
},600_000);

test('a predicate declared in another Script narrows the reads it controls',()=>{
 let precise=0;
 // The predicate's Script, then a Script that redeclares or replaces it (or
 // nothing), then the Script that calls it.
 const between=['','function p() { return true; }','p = function () { return true; };','var p;'];
 for(let index=0;index<fixed.length+48;index++){
  const generated=index>=fixed.length,{test,shape,input}=generated?{test:condition('v',2),shape:random(shapes.length),input:pick(inputs)}:fixed[index]!;
  const middle=generated?pick(between):between[index%2===0?0:1+random(3)]!;
  const sources=[`var o = {toString: function () { return "evil()"; }, valueOf: function () { return "evil()"; }};
var fn = function () {}; fn.toString = function () { return "evil()"; };
function p(v) { return ${test}; }
`,middle,`function f(x) { ${shapes[shape]!('p(x)')} }
eval(f(${input}));
`];
  const joined=sources.join('\n'),evaluated:string[]=[],context=vm.createContext({eval:(text:unknown)=>{evaluated.push(String(text));}});
  for(const source of sources)vm.runInContext(source,context);
  const {program:built,roots}=scripts(sources),choices=sourceEvaluationInvocations(built,{roots})[0]?.choices??null;
  expect({source:joined,admitted:choices===null||choices.includes(evaluated[0]!)}).toEqual({source:joined,admitted:true});
  const truthy=(value:unknown):boolean=>vm.runInNewContext(`(function (v) { return ${test}; })`)(value) as boolean;
  const excludesObjects=middle===''&&[{},function(){},[]].every(value=>truthy(value)!==readWhen[shape]);
  if(excludesObjects){precise++;expect({source:joined,choices}).toEqual({source:joined,choices:expect.not.arrayContaining(['evil()'])});}
 }
 expect(precise).toBeGreaterThan(0);
},600_000);
