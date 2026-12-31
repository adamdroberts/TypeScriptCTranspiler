import {expect,test} from 'bun:test';
import {evaluatedByNode,proposedAfterRounds} from './eval-rounds';

/* Object.getOwnPropertyDescriptor and Reflect.getOwnPropertyDescriptor
 * (ES2026 20.1.2.8, 28.1.7) call the object's [[GetOwnProperty]]. A
 * Proxy's (10.5.5) calls its getOwnPropertyDescriptor trap: an undefined
 * result is undefined; an Object is read by ToPropertyDescriptor (running
 * its getters), completed, checked against the target, and returned as
 * FromPropertyDescriptor's fresh object; anything else, or a result the
 * target's invariants reject, throws a TypeError. Without a trap the
 * target answers. Each program reads the descriptor and evaluates what it
 * finds; the analysis must cover what Node evaluates. */

const prelude='const target = {a: "fa;", b: "fb;"};\nObject.defineProperty(target, "fixed", {value: "fx;", configurable: false});\n';
const CASES:readonly {name:string;handler:string;read:string}[]=[
 {name:'another key\'s descriptor',handler:'{getOwnPropertyDescriptor(t, key) { return Reflect.getOwnPropertyDescriptor(t, key === "a" ? "b" : key); }}',read:'var s = Object.getOwnPropertyDescriptor(proxy, "a").value;'},
 {name:'through Reflect',handler:'{getOwnPropertyDescriptor(t, key) { return Reflect.getOwnPropertyDescriptor(t, "b"); }}',read:'var s = Reflect.getOwnPropertyDescriptor(proxy, "a").value;'},
 {name:'a literal descriptor',handler:'{getOwnPropertyDescriptor(t, key) { return {value: "tv;", configurable: true}; }}',read:'var s = Object.getOwnPropertyDescriptor(proxy, "a").value;'},
 {name:'a getter field',handler:'{getOwnPropertyDescriptor(t, key) { return {get value() { return "gv;"; }, configurable: true}; }}',read:'var s = Object.getOwnPropertyDescriptor(proxy, "a").value;'},
 {name:'an accessor descriptor',handler:'{getOwnPropertyDescriptor(t, key) { return {get() { return "ag;"; }, configurable: true}; }}',read:'var s = Object.getOwnPropertyDescriptor(proxy, "a").get();'},
 {name:'undefined',handler:'{getOwnPropertyDescriptor(t, key) { return undefined; }}',read:'var s = Object.getOwnPropertyDescriptor(proxy, "a") === undefined ? "u;" : "d;";'},
 {name:'a non-object',handler:'{getOwnPropertyDescriptor(t, key) { return 1; }}',read:'var s; try { Object.getOwnPropertyDescriptor(proxy, "a"); s = "n;"; } catch (e) { s = e instanceof TypeError ? "t;" : "o;"; }'},
 {name:'an invariant violation',handler:'{getOwnPropertyDescriptor(t, key) { return undefined; }}',read:'var s; try { Object.getOwnPropertyDescriptor(proxy, "fixed"); s = "n;"; } catch (e) { s = e instanceof TypeError ? "t;" : "o;"; }'},
 {name:'no trap',handler:'{}',read:'var s = Object.getOwnPropertyDescriptor(proxy, "a").value;'},
 {name:'every key',handler:'{getOwnPropertyDescriptor(t, key) { return Reflect.getOwnPropertyDescriptor(t, key === "a" ? "b" : key); }}',read:'var s = Object.getOwnPropertyDescriptors(proxy).a.value;'},
 {name:'a fresh object',handler:'{getOwnPropertyDescriptor(t, key) { return saved; }}',read:'var s = Object.getOwnPropertyDescriptor(proxy, "a") === saved ? "same;" : "fresh;";'},
 {name:'a definition of the result',handler:'{getOwnPropertyDescriptor(t, key) { return Reflect.getOwnPropertyDescriptor(t, "b"); }}',read:'Object.defineProperty(target, "a", Object.getOwnPropertyDescriptor(proxy, "a"));\nvar s = target.a;'},
];

test('Object.getOwnPropertyDescriptor of a Proxy runs its trap',async()=>{
 const sources=CASES.map(entry=>`${prelude}var saved = {value: "sv;", configurable: true};\nconst proxy = new Proxy(target, ${entry.handler});\n${entry.read}\neval(s);`);
 const actual=evaluatedByNode(sources);
 expect(actual).toEqual([['fb;'],['fb;'],['tv;'],['gv;'],['ag;'],['u;'],['t;'],['t;'],['fa;'],['fb;'],['fresh;'],['fb;']]);
 const results=[];
 for(const [index,source] of sources.entries()){const choices=await proposedAfterRounds(source);results.push({name:CASES[index]!.name,covered:choices===null||actual[index]!.every(value=>!!choices?.includes(value))});}
 expect(results).toEqual(CASES.map(entry=>({name:entry.name,covered:true})));
});

// Each level's [[GetOwnProperty]] calls its target's twice (the trap's
// forward and the invariant check), so Node's run takes 2^depth calls; the
// analysis sees one Proxy allocation site whatever the depth.
test('a chain of forwarding Proxies reads the innermost target',async()=>{
 const depth=16,source=`${prelude}let proxy = target;\nfor (let i = 0; i < ${depth}; i++) proxy = new Proxy(proxy, {getOwnPropertyDescriptor(t, key) { return Reflect.getOwnPropertyDescriptor(t, key); }});\nvar s = Object.getOwnPropertyDescriptor(proxy, "a").value;\neval(s);`;
 expect(evaluatedByNode([source])).toEqual([['fa;']]);
 const started=performance.now(),choices=await proposedAfterRounds(source);
 expect(choices===null||!!choices?.includes('fa;')).toBe(true);
 expect(performance.now()-started).toBeLessThan(20_000);
});

// Without a getOwnPropertyDescriptor trap (absent, undefined or null), a
// Proxy's [[GetOwnProperty]] returns its target's (ES2026 10.5.5 step 7),
// so the analysis gives exactly the target's descriptor, not unknown. A
// trapless Proxy over a trapping one still runs the inner trap.
test('without a trap the target answers exactly',async()=>{
 const chain=(depth:number)=>`let proxy = target;\nfor (let i = 0; i < ${depth}; i++) proxy = new Proxy(proxy, {});\n`;
 const cases:readonly {name:string;body:string;exact:boolean}[]=[
  {name:'an empty handler',body:'const proxy = new Proxy(target, {});\nvar s = Object.getOwnPropertyDescriptor(proxy, "a").value;',exact:true},
  {name:'an undefined trap',body:'const proxy = new Proxy(target, {getOwnPropertyDescriptor: undefined});\nvar s = Reflect.getOwnPropertyDescriptor(proxy, "b").value;',exact:true},
  {name:'a null trap',body:'const proxy = new Proxy(target, {getOwnPropertyDescriptor: null});\nvar s = Object.getOwnPropertyDescriptor(proxy, "a").value;',exact:true},
  {name:'an absent key',body:'const proxy = new Proxy(target, {});\nvar s = Object.getOwnPropertyDescriptor(proxy, "zz") === undefined ? "u;" : "d;";',exact:true},
  {name:'a non-configurable key',body:'const proxy = new Proxy(target, {});\nvar s = Object.getOwnPropertyDescriptor(proxy, "fixed").configurable ? "c;" : "n;";',exact:false},
  {name:'a trapless chain',body:chain(300)+'var s = Object.getOwnPropertyDescriptor(proxy, "a").value;',exact:true},
  {name:'over a trapping Proxy',body:'const inner = new Proxy(target, {getOwnPropertyDescriptor(t, key) { return Reflect.getOwnPropertyDescriptor(t, "b"); }});\nconst proxy = new Proxy(inner, {});\nvar s = Object.getOwnPropertyDescriptor(proxy, "a").value;',exact:false},
 ];
 const sources=cases.map(entry=>`${prelude}${entry.body}\neval(s);`);
 const actual=evaluatedByNode(sources);
 expect(actual).toEqual([['fa;'],['fb;'],['fa;'],['u;'],['n;'],['fa;'],['fb;']]);
 const results=[];
 for(const [index,source] of sources.entries()){
  const entry=cases[index]!,choices=await proposedAfterRounds(source);
  results.push({name:entry.name,proposed:entry.exact?[...choices??['unknown']].sort():actual[index]!.every(value=>choices===null||!!choices?.includes(value))});
 }
 expect(results).toEqual(cases.map((entry,index)=>({name:entry.name,proposed:entry.exact?actual[index]!:true})));
});
