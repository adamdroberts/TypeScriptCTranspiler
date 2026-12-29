import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* %TypedArray%.prototype's callback natives (ES2026 23.2.3) call their
 * callback with « kValue, 𝔽(k), O » (reduce and reduceRight with the
 * accumulator first, sort and toSorted with two elements). kValue is a
 * TypedArray element (a Number or a BigInt), k an integer index, O the
 * validated receiver, and the this value is thisArg (undefined for reduce
 * and the comparators). The analysis passes exactly those values; an index
 * read with the callback's index or element is therefore an indexed read,
 * not a read of every property (and inherited method) of the base.
 *
 * Generated programs call each callback native and evaluate a string read
 * with the element, the index, the receiver or the this value. They are
 * checked against the Node 26 reference (every evaluated source is
 * proposed), and each evaluation proposes a finite set of sources. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):unknown[][] {
 const driver='const sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];new Function("eval",source)(value=>{seen.push(value);});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}

const METHODS=['forEach','map','filter','some','every','find','findIndex','findLast','findLastIndex','reduce','reduceRight','sort','toSorted'] as const;
type Method=typeof METHODS[number];
type Read='element'|'index'|'receiver'|'this';
function parameters(method:Method):{list:string;value:string;index:string;receiver:string} {
 if(method==='reduce'||method==='reduceRight')return {list:'acc,v,i,o',value:'v',index:'i',receiver:'o'};
 if(method==='sort'||method==='toSorted')return {list:'v,w',value:'w',index:'',receiver:''};
 return {list:'v,i,o',value:'v',index:'i',receiver:'o'};
}
function program(method:Method,read:Read):string {
 const {list,value,index,receiver}=parameters(method),reduction=method==='reduce'||method==='reduceRight';
 const comparator=method==='sort'||method==='toSorted';
 // Each predicate holds of no value the algorithm passes.
 const fails=read==='element'?`typeof ${value}==="object"`:read==='index'?`typeof ${index}!=="number"`:read==='receiver'?`typeof ${receiver}!=="object"`:'this.k!==2';
 const lines=['var s="y;";','var ta=new Int8Array([0,1,2]);'];
 const body=`{ if(${fails})s="x;"; return ${reduction?'acc':comparator?'0':'false'}; }`;
 const thisArg=read==='this'?',{k:2}':reduction?',0':'';
 lines.push(`ta.${method}(function(${list})${body}${thisArg});`);
 lines.push('eval(s);');
 return lines.join('\n');
}

test('TypedArray callback natives pass the element, the index, the receiver and thisArg',()=>{
 const shapes:{method:Method;read:Read}[]=[];
 for(const method of METHODS)for(const read of ['element','index','receiver','this'] as const){
  // A comparator receives two elements and an undefined this value.
  if((method==='sort'||method==='toSorted')&&read!=='element')continue;
  if((method==='reduce'||method==='reduceRight')&&read==='this')continue;
  shapes.push({method,read});
 }
 const sources=shapes.map(shape=>program(shape.method,shape.read)),actuals=evaluated(sources);
 const results:{source:string;choices:(readonly string[]|null)[]}[]=[];
 for(const [index,source] of sources.entries()){
  const choices=proposed(source);
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  results.push({source,choices});
 }
 expect(results).toEqual(sources.map(source=>({source,choices:[['y;']]})));
},600_000);

/* A callback that stores a value read at its index into the TypedArray it
 * iterates: with an unknown index the read reached every inherited method
 * of the base, which the store put among the TypedArray's elements, whose
 * method reads then called them again without end. */
test('an indexed store from a TypedArray callback stays an indexed store',()=>{
 const source=['var src=["a;","b;","c;"];','var ta=new Int8Array(3);',
  'ta.findIndex(function(v,i){ ta[i]=src[i]; });','eval(src[ta[0]]);'].join('\n');
 const choices=proposed(source);
 expect(choices.length).toBe(1);
},120_000);
