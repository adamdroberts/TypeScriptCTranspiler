import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Array.prototype and %TypedArray%.prototype indexOf, lastIndexOf and
 * includes (ES2026 23.1.3.17, 23.1.3.20, 23.1.3.16; 23.2.3.17, 23.2.3.20,
 * 23.2.3.16) only compare their search element with the receiver's elements
 * (IsStrictlyEqual, SameValueZero): no property of it is read, nothing calls
 * it, and the native keeps no reference to it. A program object searched for
 * is therefore not one a native could later hand back, and a function the
 * program then stores on it is called only by the program, with the
 * program's arguments.
 *
 * Generated programs search for an object (a built-in constructor, a plain
 * object, a function) with each member, then store a function on it that
 * records whether it received a Number, call it with one, and evaluate the
 * record. Each runs here with eval captured: the analysis proposes every
 * source the program evaluates and the Number record, never the non-Number
 * one. */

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

const SEARCHES=['[1].indexOf(X)','[1].lastIndexOf(X)','[1].includes(X)','[1].indexOf(X,0)','new Int8Array(1).indexOf(X)','new Int8Array(1).lastIndexOf(X)','new Int8Array(1).includes(X)'] as const;
const OBJECTS=['BigInt64Array','{}','function(){}'] as const;

test('a searched-for object is not one a native can hand back',()=>{
 const results:{source:string;choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 for(const search of SEARCHES)for(const object of OBJECTS){
  const source=['var s="a;";',`var X=${object};`,`var r=${search};`,'X.k=function(c){ if(typeof c!=="number")s="x;"; else s="n;"; };','X.k(1);','eval(s);'].join('\n');
  const actual=evaluated(source),choices=proposed(source);
  for(const [position,value] of actual.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  // The stored function runs only with the program's Number: "x;" is never
  // proposed ("a;" may remain, as without any search).
  const first=choices[0]??null;
  results.push({source,choices});expected.push({source,choices:[first!==null&&first.includes('n;')&&!first.includes('x;')?first:['n;']]});
 }
 expect(results).toEqual(expected);
},600_000);

/* fromIndex is converted (ToIntegerOrInfinity): its valueOf still runs. */
test('the converted fromIndex still runs its valueOf',()=>{
 for(const member of ['indexOf','lastIndexOf','includes']){
  const source=['var s="a;";',`var r=[1].${member}(1,{valueOf:function(){ s="v;"; return 0; }});`,'eval(s);'].join('\n');
  const actual=evaluated(source),choices=proposed(source);
  expect({source,covered:choices[0]===null||(actual as string[]).every(value=>choices[0]!.includes(value))}).toEqual({source,covered:true});
 }
},120_000);
