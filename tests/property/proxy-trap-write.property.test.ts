import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A Proxy's [[Set]] (ES2026 10.5.9) calls its handler's set trap with
 * « target, P, V, Receiver »; without one it is the target's [[Set]], whose
 * OrdinarySet ends with Receiver.[[GetOwnProperty]] and
 * Receiver.[[DefineOwnProperty]] (10.1.9.2), the Proxy receiver's
 * getOwnPropertyDescriptor and defineProperty traps (10.5.5, 10.5.6). A trap
 * is an ordinary function the program wrote: what runs is its body, called
 * with the target, the key, the stored value (or a descriptor holding it) and
 * the receiver, and the target's checks that follow. No other code runs, so a
 * global the trap does not write keeps its value.
 *
 * Generated programs store through a Proxy (directly, through an object
 * inheriting from it, through Reflect.set) whose handler has a set, a
 * defineProperty or a getOwnPropertyDescriptor trap, or set and
 * defineProperty both. The trap returns true, forwards with Reflect, writes the
 * evaluated global, or calls the stored function. Each program runs here with
 * eval captured: the analysis proposes every source the program evaluates,
 * and exactly "a;" when no trap writes it. */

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

type Trap='set'|'defineProperty'|'getOwnPropertyDescriptor'|'both';
type Body='quiet'|'forward'|'write'|'call';
const parameters={set:'(o,k,v,r)',defineProperty:'(o,k,d)',getOwnPropertyDescriptor:'(o,k)'} as const;
function trap(name:keyof typeof parameters,body:Body):string {
 const forward=name==='set'?'return Reflect.set(o,k,v);':name==='defineProperty'?'return Reflect.defineProperty(o,k,d);':'return Reflect.getOwnPropertyDescriptor(o,k);';
 const statement=body==='quiet'?(name==='getOwnPropertyDescriptor'?'return undefined;':'return true;'):body==='forward'?forward:
  body==='write'?`s="t;";${forward}`:name==='set'?'if(typeof v==="function")v();return true;':name==='defineProperty'?'if(typeof d.value==="function")d.value();return true;':forward;
 return `${name}${parameters[name]}{${statement}}`;
}
function handler(kind:Trap,body:Body):string {
 return `{${kind==='both'?`${trap('set',body)},${trap('defineProperty',body)}`:trap(kind,body)}}`;
}
const stores=[(q:string,v:string)=>`${q}.k=${v};`,(q:string,v:string)=>`${q}[0]=${v};`,(q:string,v:string)=>`Object.create(${q}).k=${v};`,(q:string,v:string)=>`Reflect.set(${q},"k",${v});`] as const;

test('a store through a Proxy runs its traps and nothing else',()=>{
 const results:{source:string;choices:(readonly string[]|null)[]}[]=[],expected:typeof results=[];
 for(const kind of ['set','defineProperty','getOwnPropertyDescriptor','both'] as const)for(const body of ['quiet','forward','write','call'] as const)for(const store of stores){
  const value=body==='call'?'function(){ s="c;"; }':'"1;"';
  const source=`var s="a;";const t={};const q=new Proxy(t,${handler(kind,body)});try{ ${store('q',value)} }catch(e){}eval(s);`;
  const actual=evaluated(source),choices=proposed(source);
  for(const [position,value] of actual.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  if(body==='quiet'||body==='forward'){results.push({source,choices});expected.push({source,choices:[['a;']]});}
  else expect({source,finite:choices.every(choice=>choice!==null)}).toEqual({source,finite:true});
 }
 expect(results).toEqual(expected);
},600_000);

/* A depth-64 chain of objects inheriting from a Proxy whose defineProperty
 * trap redefines on its target, as Test262's prototype-chain-set receivers
 * do: the store walks the chain once and the trap runs once. */
test('a store at the end of a deep prototype chain through a trapping Proxy stays exact',()=>{
 let chain='q';for(let depth=0;depth<64;depth++)chain=`Object.create(${chain})`;
 const source=`var s="a;";const t=new Int8Array([0]);const q=new Proxy(Object.create(t),{defineProperty(o,k,d){Object.defineProperty(o,k,d);return true;}});const r=${chain};r[0]={valueOf(){return 2;}};q[0]={valueOf(){return 2;}};eval(s);`;
 expect(evaluated(source)).toEqual(['a;']);
 expect(proposed(source)).toEqual([['a;']]);
},120_000);
