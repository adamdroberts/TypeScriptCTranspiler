import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Array.prototype.concat and slice (ES2026 23.1.3.2, 23.1.3.28) read their
 * receiver's and arguments' elements and copy them into the array
 * ArraySpeciesCreate returns; the analysis models that array (its elements
 * and its species construction). The native keeps no reference to any
 * element: an element reaches the program again only through the returned
 * array, never as a value some native hands back. So an object copied this
 * way is not program state a native can return, and a function the program
 * later stores on it is called only by the program, with its arguments;
 * the copy in the result is still the object itself.
 *
 * Generated programs copy an object (a built-in constructor, a plain object,
 * a function) with each form, store a function on it that records whether it
 * received a Number, call it with one (directly or through the result array),
 * and evaluate the record. Each runs here with eval captured: the analysis
 * proposes every source the program evaluates, and never the non-Number
 * record. */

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

const COPIES=[['[1].concat([X])',1],['[X].concat([])',0],['[1].concat(X)',1],['[X].slice(0)',0],['[1,X].slice(1)',0],['[[X]].concat([X]).concat([1])',1]] as const;
const OBJECTS=['BigInt64Array','{}','function(){}'] as const;

test('an element concat or slice copies is not one a native can hand back',()=>{
 const results:{source:string;choices:(readonly string[]|null)[]}[]=[];
 for(const [copy,at] of COPIES)for(const object of OBJECTS)for(const through of ['object','result'] as const){
  const call=through==='object'?'X.k(1);':`r[${at}].k(1);`;
  const source=['var s="a;";',`var X=${object};`,`var r=${copy};`,'X.k=function(c){ if(typeof c!=="number")s="x;"; else s="n;"; };',`try{ ${call} }catch(e){}`,'eval(s);'].join('\n');
  const actual=evaluated(source),choices=proposed(source);
  for(const [position,value] of actual.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  results.push({source,choices});
 }
 // The stored function runs only with the program's Number.
 expect(results.filter(result=>result.choices.some(choice=>choice===null||choice.includes('x;')))).toEqual([]);
},600_000);

/* An element's getter and conversion still run where concat reads it. */
test('a copied element\'s accessors still run',()=>{
 const source=['var s="a;";','var o={length:1,get 0(){ s="g;"; return 1; }};','o[Symbol.isConcatSpreadable]=true;','var r=[].concat(o);','eval(s);'].join('\n');
 const actual=evaluated(source),choices=proposed(source);
 expect({actual,covered:choices[0]===null||(actual as string[]).every(value=>choices[0]!.includes(value))}).toEqual({actual:['g;'],covered:true});
},120_000);
