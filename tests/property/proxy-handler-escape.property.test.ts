import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A Proxy that reaches natives (here as the prototype of another Realm's
 * intrinsic prototype) exposes its handler only as the this value of a trap
 * a native calls (ES2026 10.5): a handler that cannot have a trap stays out
 * of the escape, and a native's write, definition or deletion through the
 * Proxy is its trap's or its target's, never a property of the Proxy. The
 * receiver placeholders of `new Proxy(...)` and of the escape's
 * constructions are ordinary objects. A Proxy without a getPrototypeOf trap
 * answers OrdinaryHasInstance with its target's prototype.
 *
 * A handler is reached from natives as an object (and is mutated by them)
 * only when a trap may observe its this value.
 *
 * So a loop that installs such Proxies keeps every program binding it reads
 * known after the other Realm's script writes its intrinsics, while a trap
 * natives may call still reaches the binding it writes. */

/** The eval choices of the main script, the other Realm's eval'd script
 * given as a program file, and every source an eval of the main script may
 * receive given as a direct eval's program file too (compile closes the
 * source graph the same way, so an eval inside a trap has its effects). */
function proposed(source:string,evaluated:string):(readonly string[]|null)[] {
 const name='/src/source.js',files=new Map([[name,source]]),evaluations:{source:string;entry:string;kind:string}[]=[];
 const add=(text:string,kind:string)=>{if(evaluations.some(item=>item.source===text&&item.kind===kind))return false;const entry=`/src/eval${evaluations.length}.js`;files.set(entry,text);evaluations.push({source:text,entry,kind});return true;};
 add(evaluated,'indirect');
 for(;;){
  const options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
  host.getSourceFile=file=>files.has(file)?ts.createSourceFile(file,files.get(file)!,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
  host.readFile=file=>files.get(file);host.fileExists=file=>files.has(file);
  const calls=sourceEvaluationInvocations(ts.createProgram([...files.keys()],options,host),{host:'test262',roots:[name],evaluations})
   .filter(call=>call.node.getSourceFile().fileName===name&&!call.node.getText().startsWith('other.'));
  let added=false;
  for(const call of calls)for(const text of call.choices??[])added=add(text,'direct')||added;
  if(!added)return calls.map(call=>call.choices);
 }
}

const scripts=['Number.x=1;','Number.prototype.x=1;','delete Number.prototype.probe;','Symbol().probe=1;','0..probe=1;','Object.setPrototypeOf(Number.prototype,Object.prototype);'];
const constructorLists=['["Number"]','["Number","String","Boolean","BigInt","Symbol"]'];
const quoted=(text:string)=>JSON.stringify(text);

test('a loop of Proxies natives reach keeps program bindings known',()=>{
 const handlers=['{}','{set(target,key,value,receiver){seen+=String(key);return true;}}','{deleteProperty(target,key){seen+=String(key);return true;}}'];
 for(const script of scripts)for(const list of constructorLists)for(const handler of handlers){
  const source=`var src="1;",seen="";const other=$262.createRealm().global;for(const name of ${list}){eval(src);const prototype=other[name].prototype,parent=Object.getPrototypeOf(prototype);Object.setPrototypeOf(prototype,new Proxy(parent,${handler}));}other.eval(${quoted(script)});eval(src);`;
  expect({source,choices:proposed(source,script)}).toEqual({source,choices:[['1;'],['1;']]});
 }
});

test('a trap natives may call still writes the binding',()=>{
 // OrdinarySet (ES2026 10.1.9.2) reaches the Proxy's [[Set]] only for a key
 // the receiver's own prototype chain lacks below it: Number.prototype.x,
 // Symbol().probe and 0..probe pass through the replaced prototype, while
 // Number.x walks Function.prototype and Object.prototype, and no script
 // defines or deletes through the Proxy (checked against Node's vm Realms).
 const reaches=new Set(['Number.prototype.x=1;','Symbol().probe=1;','0..probe=1;']);
 const traps=['set(){src="2;";return true;}','defineProperty(){src="2;";return true;}','deleteProperty(){src="2;";return true;}'];
 for(const script of scripts)for(const trap of traps){
  const actual=trap.startsWith('set')&&reaches.has(script)?'2;':'1;';
  const source=`var src="1;";const other=$262.createRealm().global;for(const name of ["Symbol","Number"]){const prototype=other[name].prototype;Object.setPrototypeOf(prototype,new Proxy(Object.getPrototypeOf(prototype),{${trap}}));}other.eval(${quoted(script)});eval(src);`;
  for(const choices of proposed(source,script))expect({source,sound:choices===null||choices.includes(actual)}).toEqual({source,sound:true});
 }
});

test('instanceof through a Proxy forwards only without a getPrototypeOf trap',()=>{
 for(const loop of [false,true]){
  const run=(body:string)=>loop?`for(let i=0;i<2;i++){${body}}`:body;
  const trapless=`var src="1;";const other=$262.createRealm().global;const o=Object.create(new Proxy({},{}));${run('eval(src);o instanceof other.TypeError;')}`;
  expect({trapless,choices:proposed(trapless,'1;')}).toEqual({trapless,choices:[['1;']]});
  const trapped=`var src="1;";const other=$262.createRealm().global;const o=Object.create(new Proxy({},{getPrototypeOf(){src="2;";return null;}}));${run('o instanceof other.TypeError;eval(src);')}`;
  for(const choices of proposed(trapped,'1;'))expect({trapped,sound:choices===null||choices.includes('2;')}).toEqual({trapped,sound:true});
 }
});

test('a caught error of the other Realm stays a native value after the loop',()=>{
 for(const script of scripts)for(const strict of ['','"use strict";']){
  const evaluated=strict+script;
  const source=`var src="1;",seen="";const other=$262.createRealm().global;for(const name of ["Number","Symbol"]){const prototype=other[name].prototype,parent=Object.getPrototypeOf(prototype);Object.setPrototypeOf(prototype,new Proxy(parent,{set(t,k,v,r){seen+=String(k);return true;}}));}try{other.eval(${quoted(evaluated)});}catch(error){error instanceof other.TypeError;}eval(src);`;
  expect({source,choices:proposed(source,evaluated)}).toEqual({source,choices:[['1;']]});
 }
});

test('a handler whose traps may observe it stays reachable from natives',()=>{
 const handlers=[
  '{s:"1;",set(t,k,v,r){this.s="2;";return true;}}',
  '{s:"1;",set:function(t,k,v,r){eval("this.s=\\"2;\\"");return true;}}',
  '{s:"1;",get set(){this.s="2;";return function(){return true;};}}',
  'Object.setPrototypeOf({s:"1;"},{set(t,k,v,r){this.s="2;";return true;}})',
  // Array.prototype.push as the trap appends the trap's arguments to the
  // handler (its this value) and leaves s alone (checked against Node's vm
  // Realms).
  '{s:"1;",set:Array.prototype.push}',
 ];
 for(const handler of handlers){
  const actual=handler.includes('Array.prototype.push')?'1;':'2;';
  const source=`const other=$262.createRealm().global;const h=${handler};const prototype=other.Number.prototype;Object.setPrototypeOf(prototype,new Proxy(Object.getPrototypeOf(prototype),h));other.eval("0..probe=1;");eval(h.s);`;
  // The last evaluation is eval(h.s); an eval inside a trap is its own call.
  const choices=proposed(source,'0..probe=1;').at(-1)!;
  expect({source,sound:choices===null||choices.includes(actual)}).toEqual({source,sound:true});
 }
});

test('sixty-four Proxies installed in one loop',()=>{
 const names=Array.from({length:64},(_,index)=>['Number','String','Boolean','BigInt','Symbol','Object','Array','Function'][index%8]);
 const script='Number.x=1;delete Number.prototype.probe;Symbol().probe=1;';
 const source=`var src="1;";const other=$262.createRealm().global;for(const name of ${JSON.stringify(names)}){eval(src);const prototype=other[name].prototype,parent=Object.getPrototypeOf(prototype);Object.setPrototypeOf(prototype,new Proxy(parent,{set(t,k,v,r){return true;}}));}other.eval(${quoted(script)});eval(src);`;
 expect(proposed(source,script)).toEqual([['1;'],['1;']]);
});
