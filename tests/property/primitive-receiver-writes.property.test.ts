import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* An Array.prototype native that writes its receiver (push, unshift, pop,
 * shift, fill, reverse, splice, copyWithin, sort) begins with ToObject(this
 * value) (ES2026 23.1.3). A primitive receiver is wrapped in a fresh
 * Number, Boolean, BigInt or Symbol object (ordinary, 10.1) or String
 * object (String exotic, 10.4.3); none of their [[DefineOwnProperty]],
 * [[Set]] or [[Delete]] runs user code, so the only program code such a
 * write can reach is an accessor on the wrapper's prototype chain. The
 * write itself never makes unknown code run.
 *
 * Generated programs call each writing native on each primitive kind, with
 * no prototype accessor (the evaluated source stays exactly the program's)
 * or with a setter on the primitive's prototype at the index the native
 * stores first (the analysis proposes what the setter stores). Each runs
 * here with eval captured: the analysis proposes exactly what the program
 * evaluates. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
function evaluated(source:string):unknown[] {
 const seen:unknown[]=[];
 const saved=new Map<object,PropertyDescriptor|undefined>();
 const prototypes=[Number.prototype,String.prototype,Boolean.prototype,BigInt.prototype,Symbol.prototype];
 for(const prototype of prototypes)saved.set(prototype,Object.getOwnPropertyDescriptor(prototype,'0'));
 try{new Function('eval',source)((value:unknown)=>{seen.push(value);return undefined;});}
 finally{for(const prototype of prototypes){const descriptor=saved.get(prototype);if(descriptor)Object.defineProperty(prototype,'0',descriptor);else delete (prototype as any)['0'];}}
 return seen;
}

const RECEIVERS={number:{value:'7',prototype:'Number.prototype'},boolean:{value:'true',prototype:'Boolean.prototype'},bigint:{value:'37n',prototype:'BigInt.prototype'},symbol:{value:'Symbol("p")',prototype:'Symbol.prototype'},string:{value:'"ab"',prototype:'String.prototype'}} as const;
const CALLS=['push.call(@, 1)','unshift.call(@, 1)','pop.call(@)','shift.call(@)','fill.call(@, 1)','reverse.call(@)','splice.call(@, 0, 0, 1)','copyWithin.call(@, 0, 1)','sort.call(@)'] as const;
const SETTER=(prototype:string)=>`Object.defineProperty(${prototype}, "0", {configurable: true, set: function(v){ s = "v;"; }});`;

test('a write through a primitive receiver runs no unknown code',()=>{
 const results:{source:string;actual:unknown[];choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 for(const [,receiver] of Object.entries(RECEIVERS))for(const call of CALLS)for(const accessor of [false,true]){
  const source=['var s="a;";',accessor?SETTER(receiver.prototype):'',`try{ Array.prototype.${call.replace('@',receiver.value)}; }catch(e){}`,'eval(s);'].join('\n');
  const actual=evaluated(source),choices=proposed(source);
  results.push({source,actual,choices});
  // Without the setter the analysis proposes exactly the program's own
  // source. With it, the setter's source is proposed whenever the native
  // reaches it, and may be kept for one that does not (an
  // over-approximation, never unknown code).
  expected.push({source,actual,choices:accessor?[choices[0]&&actual.every(value=>choices[0]!.includes(value as string))&&choices[0].every(value=>value==='a;'||value==='v;')?choices[0]:['<covering subset of a; v;>']]:[actual as string[]]});
 }
 expect(results).toEqual(expected);
},600_000);
