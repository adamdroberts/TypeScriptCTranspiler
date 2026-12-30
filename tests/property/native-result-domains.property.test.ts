import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Natives whose results and exceptions the specification bounds run no
 * unknown code (ES2026):
 * - CreateListFromArrayLike (7.3.19) Gets the array-like's index values, so
 *   Reflect.apply, Function.prototype.apply and Reflect.construct over an
 *   array-like of unrepresented extent pass those values, not unknown ones;
 * - Function.prototype.toString (20.2.3.5) returns a String for every
 *   callable, and a bound function's name (20.2.3.2) is always a String;
 * - __lookupGetter__ / __lookupSetter__ (B.2.2.4, B.2.2.5) return an accessor
 *   function of the receiver's prototype chain, or undefined;
 * - isPrototypeOf (20.1.3.3) converts nothing, so it throws only a native
 *   TypeError or what a Proxy trap it reaches throws.
 *
 * Generated programs cross each operation with how the evaluated source is
 * observed: the analysis proposes exactly what node evaluates when the
 * observation runs no program code, and covers it otherwise. */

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

const NATIVE='new WeakRef(function () {}).deref()';
// Each case: the program prefix and whether its observation calls program
// code that stores "p;" (then the proposal must cover, else equal, node).
const CASES:readonly {source:string;stores:boolean}[]=[
 ...['Reflect.apply(function (x) { s = x; }, null, L)','Function.prototype.apply.call(function (x) { s = x; }, null, L)','Reflect.construct(function (x) { s = x; }, L)']
  .flatMap(call=>['{length: n, 0: "p;"}','{length: n, get 0() { return "p;"; }}','new Proxy({length: n, 0: "p;"}, {})'].map(list=>({source:`var n = [1, 1][Math.floor(Math.random())]; var L = ${list};\ntry { ${call}; } catch (e) {}`,stores:true}))),
 ...[NATIVE,'function () {}','Math.max'].flatMap(callee=>[
  {source:`var t = Function.prototype.toString.call(${callee});\ntry { t.toUpperCase(); } catch (e) {}`,stores:false},
  {source:`var b = Function.prototype.bind.call(${callee}, null);\ntry { b.name.toUpperCase(); } catch (e) {}`,stores:false},
 ]),
 ...['__lookupGetter__','__lookupSetter__'].flatMap(lookup=>[
  {source:`var g = ({})[\"${lookup}\"](k);\ntry { g(); } catch (e) {}`,stores:false},
  {source:`var g = ({get p() { s = "p;"; return 1; }, set p(v) { s = "p;"; }})[\"${lookup}\"](k);\ntry { g(); } catch (e) {}`,stores:true},
  {source:`var g = Object.create({get p() { s = "p;"; return 1; }, set p(v) { s = "p;"; }})[\"${lookup}\"](k);\ntry { g(); } catch (e) {}`,stores:true},
  {source:`var g = ${NATIVE}[\"${lookup}\"](k);\ntry { g(); } catch (e) {}`,stores:false},
 ]),
 ...['null','undefined','Object.prototype',NATIVE].map(receiver=>({source:`try { Object.prototype.isPrototypeOf.call(${receiver}, {}); } catch (e) { try { e.constructor.name.toUpperCase(); } catch (f) {} }`,stores:false})),
];

test('bounded native results and exceptions run no unknown code',()=>{
 const results:{source:string;actual:unknown[];choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 for(const {source:body,stores} of CASES){
  const source=['var s = "a;", k = "p";',body,'eval(s);'].join('\n');
  const actual=evaluated(source),choices=proposed(source);
  results.push({source,actual,choices});
  expected.push({source,actual,choices:stores?[choices[0]&&actual.every(value=>choices[0]!.includes(value as string))&&choices[0].every(value=>value==='a;'||value==='p;')?choices[0]:['<covering subset of a; p;>']]:[actual as string[]]});
 }
 expect(results).toEqual(expected);
},600_000);
