import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* HasOwnProperty (ES2026 7.3.12), which Object.prototype.hasOwnProperty and
 * Object.hasOwn perform after ToPropertyKey and ToObject, is one
 * [[GetOwnProperty]] call. On a Proxy that is its getOwnPropertyDescriptor
 * trap with « target, P » and the target's invariant checks (10.5.5), or,
 * without the trap, the target's own [[GetOwnProperty]]. Only the trap is
 * program code; nothing else runs.
 *
 * Generated programs query an own property of a Proxy (trapless, with a
 * quiet or forwarding getOwnPropertyDescriptor trap, with one that writes the
 * evaluated global, or with only an unrelated trap, over an ordinary or a
 * TypedArray-inheriting target) through hasOwnProperty, a borrowed
 * hasOwnProperty, or Object.hasOwn. Each runs here with eval captured: the
 * analysis proposes every source the program evaluates, exactly "a;" when no
 * trap writes it. */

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

const handlers={
 trapless:'{}',
 quiet:'{getOwnPropertyDescriptor(t,k){return undefined;}}',
 forward:'{getOwnPropertyDescriptor(t,k){return Reflect.getOwnPropertyDescriptor(t,k);}}',
 unrelated:'{defineProperty(t,k,d){return true;}}',
 write:'{getOwnPropertyDescriptor(t,k){s="t;";return Reflect.getOwnPropertyDescriptor(t,k);}}',
} as const;
const targets=['{}','{k:1}','Object.create(new Int8Array([0]))'] as const;
const queries=[(q:string,k:string)=>`${q}.hasOwnProperty(${k})`,(q:string,k:string)=>`Object.prototype.hasOwnProperty.call(${q},${k})`,(q:string,k:string)=>`Object.hasOwn(${q},${k})`] as const;

test('an own-property query on a Proxy runs only its getOwnPropertyDescriptor trap',()=>{
 const results:{source:string;choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 for(const [kind,handler] of Object.entries(handlers))for(const target of targets)for(const query of queries)for(const key of ['"k"','1.5','0']){
  const source=`var s="a;";const q=new Proxy(${target},${handler});try{ var r=${query('q',key)}; }catch(e){}eval(s);`;
  const actual=evaluated(source),choices=proposed(source);
  for(const [position,value] of actual.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  if(kind==='write')expect({source,finite:choices.every(choice=>choice!==null)}).toEqual({source,finite:true});
  else {results.push({source,choices});expected.push({source,choices:[['a;']]});}
 }
 expect(results).toEqual(expected);
},600_000);
