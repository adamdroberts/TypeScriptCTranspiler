import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Array.from on %Array% (ES2026 23.1.2.1) with an iterable item (an Array:
 * GetMethod(items, @@iterator) is %Array.prototype.values%) collects the
 * values the iterator yields into a new Array. The analysis merges those
 * values into the one element location of the site's fresh Array, so the
 * work it does cannot depend on the item's length: an Array of a million
 * elements copies like one of a single element.
 *
 * Generated programs build an Array (a literal, or `length` set and then
 * filled, or pushed in a loop) of a String or of functions returning one,
 * copy it with Array.from, read an element (or call it) and evaluate the
 * result. Each runs here with eval captured: the analysis proposes exactly
 * the source the program evaluates. A 1,000,000-element Array copied under
 * a 20,000-cell budget is the high-length stress. */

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

const VALUES=[{make:'"v;"',read:'r[@]'},{make:'function(){ return "v;"; }',read:'r[@]()'}] as const;
const BUILDS=[
 (length:number,value:string)=>`var a=[${Array.from({length},()=>value).join(',')}];`,
 (length:number,value:string)=>`var a=[]; a.length=${length}; a.fill(${value},0);`,
 (length:number,value:string)=>`var a=[]; for(var i=0;i<${length};i++) a.push(${value});`,
];

test('Array.from copies an Array of any length exactly',()=>{
 const results:{source:string;choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 for(const length of [1,2,7,64])for(const value of VALUES)for(const build of BUILDS){
  const source=['var s="a;";',build(length,value.make),'var r=Array.from(a);',`s=${value.read.replace('@',String(length-1))};`,'eval(s);'].join('\n');
  const actual=evaluated(source);
  expect({source,actual}).toEqual({source,actual:['v;']});
  results.push({source,choices:proposed(source)});expected.push({source,choices:[['v;']]});
 }
 expect(results).toEqual(expected);
},600_000);

test('a 1,000,000-element Array.from stays within a 20,000-cell budget',()=>{
 const source=['var s="a;";','var a=[]; a.length=1000000; a.fill("v;",0);','var r=Array.from(a);','s=r[999999];','eval(s);'].join('\n');
 const prior=process.env.TSC2C_SOURCE_ANALYSIS_CELLS;process.env.TSC2C_SOURCE_ANALYSIS_CELLS='20000';
 try{expect(proposed(source)).toEqual([['v;']]);}
 finally{if(prior===undefined)delete process.env.TSC2C_SOURCE_ANALYSIS_CELLS;else process.env.TSC2C_SOURCE_ANALYSIS_CELLS=prior;}
},120_000);
