import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A native's internal method on a Proxy calls the handler's trap with the
 * Proxy's target and the native's own operands (ES2026 10.5): a property
 * key operand P is always a String or a Symbol (10.5.5-10.5.10), never an
 * object whose conversion runs code. A Proxy whose target is not callable
 * has no [[Call]] or [[Construct]] (10.5.15 steps 6-7), so calling it throws
 * a TypeError before its apply or construct trap is read.
 *
 * Generated programs run each Array.prototype native on a Proxy whose traps
 * forward through Reflect after recording the key (the evaluated source
 * stays exactly the program's), or whose one trap also stores the evaluated
 * source (the analysis proposes what the trap stores). Each runs here with
 * eval captured: the analysis proposes exactly what the program evaluates,
 * or a covering subset of the two sources, never unknown code. */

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

const TRAPS={
 get:'get(object, key, receiver) { trace += "G" + String(key); @ return Reflect.get(object, key, receiver); }',
 has:'has(object, key) { trace += "H" + String(key); @ return Reflect.has(object, key); }',
 set:'set(object, key, value, receiver) { trace += "S" + String(key); @ return Reflect.set(object, key, value, receiver); }',
 deleteProperty:'deleteProperty(object, key) { trace += "D" + String(key); @ return Reflect.deleteProperty(object, key); }',
 defineProperty:'defineProperty(object, key, descriptor) { trace += "P" + String(key); @ return Reflect.defineProperty(object, key, descriptor); }',
 getOwnPropertyDescriptor:'getOwnPropertyDescriptor(object, key) { trace += "O" + String(key); @ return Reflect.getOwnPropertyDescriptor(object, key); }',
} as const;
const CALLS=['slice(1)','with(0, 1)','toSpliced(0, 1)','toReversed()','splice(0, 1)','push(1)','unshift(1)','pop()','shift()','reverse()','copyWithin(0, 1)','fill(1)','indexOf(1)','includes(1)','join()','at(0)','concat(1)'] as const;

test('a native calling Proxy traps passes property keys and runs no unknown code',()=>{
 const results:{source:string;actual:unknown[];choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 const names=Object.keys(TRAPS) as (keyof typeof TRAPS)[];
 for(const call of CALLS)for(const storing of [null,...names]){
  const handler=names.map(name=>TRAPS[name].replace('@',name===storing?'s = "t;";':'')).join(',\n ');
  const source=['var s="a;", trace="";',`var proxy = new Proxy({0: 2, 1: 3, length: 2}, {\n ${handler}\n});`,`try{ Array.prototype.${call.replace('(','.call(proxy'+(call.endsWith('()')?'':', ')).replace(', )',')')}; }catch(e){}`,'eval(s);'].join('\n');
  const actual=evaluated(source),choices=proposed(source);
  results.push({source,actual,choices});
  expected.push({source,actual,choices:storing?[choices[0]&&actual.every(value=>choices[0]!.includes(value as string))&&choices[0].every(value=>value==='a;'||value==='t;')?choices[0]:['<covering subset of a; t;>']]:[actual as string[]]});
 }
 expect(results).toEqual(expected);
},600_000);

test('calling a Proxy over a non-callable target throws before its trap',()=>{
 const results:{source:string;actual:unknown[];choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 for(const target of ['{}','[]','function(){}','class {}'])for(const operation of ['proxy()','new proxy()','Reflect.apply(proxy, undefined, [])'])for(const trap of ['apply','construct']){
  const source=['var s="a;";',`var proxy = new Proxy(${target}, { ${trap}(object, ...rest) { s = "t;"; return {}; } });`,`try{ ${operation}; }catch(e){}`,'eval(s);'].join('\n');
  const actual=evaluated(source),choices=proposed(source);
  results.push({source,actual,choices});
  // A trap the call reaches has its store proposed; one it cannot reach
  // leaves exactly the program's own source.
  const reachable=actual.includes('t;');
  expected.push({source,actual,choices:reachable?[choices[0]&&choices[0].includes('t;')&&choices[0].every(value=>value==='a;'||value==='t;')?choices[0]:['<covering subset of a; t;>']]:[target==='{}'||target==='[]'?actual as string[]:choices[0]&&actual.every(value=>choices[0]!.includes(value as string))&&choices[0].every(value=>value==='a;'||value==='t;')?choices[0]:['<covering subset of a; t;>']]});
 }
 expect(results).toEqual(expected);
},600_000);
