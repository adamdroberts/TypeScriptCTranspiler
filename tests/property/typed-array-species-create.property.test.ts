import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* TypedArraySpeciesCreate (ES2026 23.2.4.1) reads the receiver's
 * "constructor" (a getter there runs), then its @@species; undefined (either
 * one) or null (@@species) selects the default constructor, a non-Object
 * constructor or a non-constructor species throws a TypeError, and the
 * species is constructed (TypedArrayCreateFromConstructor, 23.2.4.4) with
 * « 𝔽(length) » for slice, map and filter, or « buffer, 𝔽(byteOffset) [,
 * 𝔽(length)] » for subarray: Numbers and the receiver's ArrayBuffer, never a
 * value the program did not create or a native's arbitrary object.
 *
 * Generated programs give a TypedArray a species function (through a data or
 * accessor "constructor", or an undefined species) that records the type of
 * the length it receives, call each species member, and evaluate the
 * record. Each runs here with eval captured: the analysis proposes every
 * source the program evaluates, the Number record and never the non-Number
 * one when a species runs, and exactly the unchanged source when none does. */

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

const MEMBERS={slice:'slice()',map:'map(function(v){return v;})',filter:'filter(function(){return true;})',subarray:'subarray(0)'} as const;
type Member=keyof typeof MEMBERS;
type Install='data'|'getter'|'undefined-species'|'undefined-constructor';
function program(member:Member,install:Install):string {
 // The Number operand the algorithm passes: the length, or subarray's byteOffset.
 const operand=member==='subarray'?'arguments[1]':'arguments[0]';
 const species=`function(){ if(typeof ${operand}!=="number")s="x;"; else s="n;"; return new Int8Array(4); }`;
 const lines=['var s="a;";','var ta=new Int8Array([1,2,3]);'];
 if(install==='data')lines.push(`ta.constructor={}; ta.constructor[Symbol.species]=${species};`);
 if(install==='getter')lines.push(`Object.defineProperty(ta,"constructor",{get:function(){ var C={}; C[Symbol.species]=${species}; return C; }});`);
 if(install==='undefined-species')lines.push('ta.constructor={}; ta.constructor[Symbol.species]=undefined;');
 if(install==='undefined-constructor')lines.push('ta.constructor=undefined;');
 lines.push(`try{ var r=ta.${MEMBERS[member]}; }catch(e){}`,'eval(s);');
 return lines.join('\n');
}

test('TypedArray species members construct their species with the algorithm\'s operands',()=>{
 const results:{source:string;choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 for(const member of Object.keys(MEMBERS) as Member[])for(const install of ['data','getter','undefined-species','undefined-constructor'] as const){
  const source=program(member,install),actual=evaluated(source),choices=proposed(source);
  for(const [position,value] of actual.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  // A species that runs receives a Number: "x;" is never proposed. Whether
  // the species construction completes is not proven, so "a;" may remain.
  if(install==='data'||install==='getter'){
   const first=choices[0]??null;
   expect({source,number:first!==null&&first.includes('n;')&&!first.includes('x;')}).toEqual({source,number:true});
  }
  else {results.push({source,choices});expected.push({source,choices:[['a;']]});}
 }
 expect(results).toEqual(expected);
},600_000);

/* Test262's detached-buffer-custom-ctor tests build the species result with
 * the harness's argument factories, which iterate a non-primitive operand:
 * a Number length keeps that a fresh array of a known extent. */
test('a species function that builds its result from the length stays bounded',()=>{
 const source=['var s="a;";','var ta=new Int8Array(1);','function make(n){ return typeof n==="number"?Array.from({length:n},function(){return 0;}):Array.from(n); }',
  'ta.constructor={}; ta.constructor[Symbol.species]=function(count){ return new Int8Array(make(count)); };','try{ ta.slice(); ta.map(function(v){return v;}); ta.filter(function(){return true;}); }catch(e){}','eval(s);'].join('\n');
 expect(evaluated(source)).toEqual(['a;']);
 expect(proposed(source)).toEqual([['a;']]);
},120_000);
