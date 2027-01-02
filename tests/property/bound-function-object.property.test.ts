import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {nodeReferenceSync} from './node-reference';

/* A bound function exotic object (ES2026 10.4.1) has the ordinary object
 * internal methods except [[Call]] and [[Construct]]. Function.prototype.bind
 * (20.2.3.2) gives it exactly two own properties, "length" and "name", both
 * non-enumerable (SetFunctionLength, SetFunctionName), so its enumerable keys
 * are those a program defines. Its [[Construct]] (10.4.1.2) replaces a
 * newTarget that is the bound function itself with the target (step 5), so
 * `new.target` and the instance's prototype come from the target, or from a
 * distinct newTarget, never from the bound function.
 *
 * Each generated program binds a function, a class or a derived class
 * (through zero, one or two binds, with bound arguments) and constructs it
 * with `new`, Reflect.construct with and without a newTarget, or a subclass
 * of the bound function; it reports which function `new.target` was and
 * which prototype the instance has. The reports must equal Node 26's. The
 * key listings of a bound function must include Node's and equal those of
 * an ordinary function with the same program-defined keys. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
/** What eval receives in each program, each run in a fresh Node Realm. */
function evaluated(sources:readonly string[]):string[][] {
 const script='const fs=require("node:fs"),vm=require("node:vm");const sources=JSON.parse(fs.readFileSync(0,"utf8"));fs.writeSync(1,JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source,{eval:value=>{seen.push(value);}});return seen;})));';
 const reference=nodeReferenceSync(['node','-e',script],{stdin:new TextEncoder().encode(JSON.stringify(sources)),stdout:'pipe',stderr:'pipe',timeout:120_000});
 expect({exitCode:reference.exitCode,stderr:reference.stderr.toString()}).toEqual({exitCode:0,stderr:''});
 return JSON.parse(reference.stdout.toString());
}

const TARGETS:Readonly<Record<string,string>>={
 function:'function T(a, b) { eval(new.target.tag); this.a = a; }',
 class:'class T { constructor(a) { eval(new.target.tag); this.a = a; } }',
 derived:'class Base { constructor(a) { eval(new.target.tag); this.a = a; } }\nclass T extends Base { constructor(...args) { super(...args); } }',
};
const BINDS:readonly string[]=['var g = T.bind(null);','var g = T.bind(null, 1);','var g = T.bind(null).bind(null, 2);'];
// Each function and prototype names itself: the constructor evaluates
// new.target's tag and the program evaluates the instance prototype's.
const TAGS='T.tag = "T;"; T.prototype.tag = "t;"; Other.tag = "O;"; Other.prototype.tag = "o;"; g.tag = "g;";';
const CONSTRUCTIONS:readonly string[]=[
 'var o = new g(3);',
 'var o = Reflect.construct(g, [3]);',
 'var o = Reflect.construct(g, [3], g);',
 'var o = Reflect.construct(g, [3], Other);',
 // ClassDefinitionEvaluation reads the superclass's "prototype",
 // which a bound function lacks until the program gives it one.
 'g.prototype = T.prototype;\nclass E extends g {}\nE.tag = "E;"; Object.defineProperty(E.prototype, "tag", {value: "e;"});\nvar o = new E(3);',
];
const program=(target:string,bind:string,construction:string):string=>`${target}\nfunction Other() {}\n${bind}\n${TAGS}\n${construction}\neval(Object.getPrototypeOf(o).tag);\n`;

test('a bound function\'s [[Construct]] takes newTarget and the prototype from its target',()=>{
 const sources:string[]=[];
 for(const target of Object.values(TARGETS))for(const bind of BINDS)for(const construction of CONSTRUCTIONS)sources.push(program(target,bind,construction));
 // One chain of sixteen binds.
 sources.push(program(TARGETS.class!,`var g = T${'.bind(null)'.repeat(16)};`,'var o = Reflect.construct(g, [3]);'));
 const actual=evaluated(sources);
 const results=sources.map(source=>({source,choices:proposed(source)}));
 expect(results).toEqual(sources.map((source,index)=>({source,choices:actual[index]!.map(value=>[value])})));
});

test('a bound function\'s enumerable keys are the program\'s',()=>{
 const listings:readonly string[]=['for (var k in g) eval("\'" + k + "\'");','var ks = Object.keys(g); for (var i = 0; i < ks.length; i++) eval("\'" + ks[i] + "\'");'];
 const definitions:readonly string[]=['','g.q = 1;','g.q = 1; Object.defineProperty(g, "h", {value: 2, enumerable: false});','g[Symbol.iterator] = 0; g.r = 0;'];
 const results:{source:string;covered:boolean;asOrdinary:boolean}[]=[];
 const sources:string[]=[],ordinary:string[]=[];
 for(const listing of listings)for(const definition of definitions){
  sources.push(`var g = function f(a) {}.bind(null);\n${definition}\n${listing}\n`);
  ordinary.push(`var g = function f(a) {};\n${definition}\n${listing}\n`);
 }
 const actual=evaluated(sources);
 sources.forEach((source,index)=>{
  const choices=proposed(source),plain=proposed(ordinary[index]!);
  results.push({source,covered:actual[index]!.every((value,call)=>!!choices[call]&&choices[call]!.includes(value)),asOrdinary:JSON.stringify(choices)===JSON.stringify(plain)});
 });
 expect(results).toEqual(sources.map(source=>({source,covered:true,asOrdinary:true})));
});
