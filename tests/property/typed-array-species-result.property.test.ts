import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* %TypedArray%.prototype slice, map, filter and subarray (ES2026 23.2.3.27,
 * 23.2.3.22, 23.2.3.10, 23.2.3.30) return exactly what TypedArraySpeciesCreate
 * (23.2.4.1) returns: the species constructor's object, or, when the
 * receiver's "constructor" is undefined or its @@species is undefined or null,
 * a new instance of the receiver's own intrinsic TypedArray constructor
 * (TypedArrayCreateSameType semantics through the default constructor). The
 * result is never an arbitrary value a native holds, so a store through it is
 * a store into that TypedArray, not into every object a native may hold.
 *
 * Generated programs make an object a native holds (an Array element that
 * Array.prototype.reverse reorders), call each species member on a TypedArray
 * with each species installation, store through the result under a named key
 * or an index, and evaluate the held object's property. Each runs here with
 * eval captured: the analysis proposes every source the program evaluates
 * and exactly the held object's unchanged value. */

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

const MEMBERS=['slice(1)','map(function(v){return v;})','filter(function(){return true;})','subarray(1)'] as const;
const INSTALLS={
 default:'',
 'undefined-constructor':'ta.constructor=undefined;',
 'undefined-species':'ta.constructor={}; ta.constructor[Symbol.species]=undefined;',
 'null-species':'ta.constructor={}; ta.constructor[Symbol.species]=null;',
 'program-species':'ta.constructor={}; ta.constructor[Symbol.species]=function(){ return new Int8Array(4); };',
} as const;
const STORES=['r["k"]="x;";','r[1]=7;'] as const;
const TYPES=['Int8Array','Float64Array','BigInt64Array'] as const;

test('a store through a species member\'s result writes only that TypedArray',()=>{
 const results:{source:string;choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 for(const type of TYPES)for(const member of MEMBERS)for(const [install,code] of Object.entries(INSTALLS))for(const store of STORES){
  // A BigInt TypedArray stores a BigInt; the program species is an Int8Array either way.
  const stored=type==='BigInt64Array'&&install!=='program-species'?store.replace('=7;','=7n;'):store;
  const source=['var s="a;";','var o={k:"a;"};','[1].reverse.call([o]);',`var ta=new ${type}(4);`,code,`try{ var r=ta.${member}; ${stored} }catch(e){}`,'s=o.k;','eval(s);'].join('\n');
  const actual=evaluated(source),choices=proposed(source);
  for(const [position,value] of actual.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  results.push({source,choices});expected.push({source,choices:[['a;']]});
 }
 expect(results).toEqual(expected);
},600_000);

/* A receiver the analysis does not represent keeps an unknown result. */
test('a species member on an unrepresented receiver stays sound',()=>{
 const source=['var s="a;";','var ta=new Int8Array(4);','var u=[ta].reverse()[0];','var r=u.subarray(1);','s=typeof r==="object"?"o;":"x;";','eval(s);'].join('\n');
 const actual=evaluated(source),choices=proposed(source);
 expect({actual,covered:choices[0]===null||(actual as string[]).every(value=>choices[0]!.includes(value))}).toEqual({actual:['o;'],covered:true});
},120_000);
