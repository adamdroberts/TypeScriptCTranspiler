import {expect,test} from 'bun:test';
import {evaluatedByNode,proposedAfterRounds} from './eval-rounds';

/* A const binding has one value in each instance of its scope. In
 *
 *   for (const key of Reflect.ownKeys(owner)) {
 *     const descriptor = Object.getOwnPropertyDescriptor(owner, key);
 *     Object.defineProperty(owner, key, descriptor);
 *   }
 *
 * the definition therefore receives the descriptor
 * getOwnPropertyDescriptor (ES2026 20.1.2.8) made for that same owner and
 * key: a primitive key converts to the same property key both times
 * (ToPropertyKey, 7.1.19, runs no code for a primitive). The analysis
 * defines each descriptor only under its own owner and key, so a
 * replace-and-restore loop leaves every property holding its own value and
 * the replacement. The correlation needs both calls to receive their
 * syntactic arguments: a bound prefix, a `with` scope, a var injected by
 * direct eval, a mutable binding, a key object whose conversion changes,
 * or a Proxy owner each break it, and each analysis still covers what
 * Node evaluates. */

/** The choices of the program's `eval(s)` site. */
const GETTERS=['Object.getOwnPropertyDescriptor','Reflect.getOwnPropertyDescriptor'] as const;
const DEFINERS=['Object.defineProperty','Reflect.defineProperty'] as const;

/** Owners whose keys are strings or Symbols, each value naming its owner
 * and key, rewritten and restored through the loop above. */
function loop(getter:string,definer:string,owners:number,keys:number,symbols:boolean):string {
 const lines=['const getDescriptor = '+getter+', define = '+definer+';','const replaced = "x;";'];
 for(let owner=0;owner<owners;owner++){
  lines.push(`const owner${owner} = {};`);
  for(let key=0;key<keys;key++)lines.push(symbols&&key%2?`owner${owner}[Symbol("k${key}")] = "o${owner}k${key};";`:`owner${owner}.k${key} = "o${owner}k${key};";`);
 }
 lines.push(`for (const owner of [${Array.from({length:owners},(_,owner)=>'owner'+owner).join(', ')}]) for (const key of Reflect.ownKeys(owner)) {`,
  ' const descriptor = getDescriptor(owner, key);',
  ' define(owner, key, {...descriptor, value: replaced});',
  ' define(owner, key, descriptor);',
  '}',
  `var s = owner${owners-1}.k0;`,
  'eval(s);');
 return lines.join('\n');
}

test('a restoring definition keeps each property its own descriptor',async()=>{
 const cases=GETTERS.flatMap(getter=>DEFINERS.flatMap(definer=>[1,2].flatMap(owners=>[false,true].map(symbols=>({getter,definer,owners,symbols,source:loop(getter,definer,owners,4,symbols)})))));
 const actual=evaluatedByNode(cases.map(entry=>entry.source));
 const results=[];
 for(const [index,entry] of cases.entries()){
  const choices=await proposedAfterRounds(entry.source),own=`o${entry.owners-1}k0;`;
  results.push({entry:{...entry,source:undefined},covered:!!choices&&actual[index]!.every(value=>choices.includes(value)),exact:!!choices&&choices.every(value=>value===own||value==='x;')});
 }
 expect(results).toEqual(cases.map(entry=>({entry:{...entry,source:undefined},covered:true,exact:true})));
});

test('the correlation holds only where both calls receive one scope instance\'s values',async()=>{
 const prelude='const getDescriptor = Object.getOwnPropertyDescriptor, define = Object.defineProperty;\nconst first = {a: "fa;", b: "fb;"}, second = {a: "sa;", b: "sb;"};\n';
 const sources=[
  // A mutable descriptor binding carries the previous key's descriptor.
  prelude+'let saved; for (const key of ["a", "b"]) { if (saved) define(first, key, saved); saved = getDescriptor(first, key); }\nvar s = first.b; eval(s);',
  // A mutable key binding changes between the two calls.
  prelude+'for (let key of ["a"]) { const descriptor = getDescriptor(first, key); key = "b"; define(first, key, descriptor); }\nvar s = first.b; eval(s);',
  // A bound prefix shifts the List: the descriptor is second's.
  prelude+'const bound = Object.getOwnPropertyDescriptor.bind(null, second);\nfor (const key of ["a"]) { const descriptor = bound(key, key); define(first, key, descriptor); }\nvar s = first.a; eval(s);',
  // A with scope's getter gives the two calls different owners.
  prelude+'let reads = 0; const scope = {get owner() { return reads++ ? second : first; }};\nfor (const key of ["a"]) with (scope) { const descriptor = getDescriptor(owner, key); define(owner, key, descriptor); }\nvar s = second.a; eval(s);',
  // A var injected by direct eval rebinds the owner between the calls.
  prelude+'const owner = first; function rebind(key) { const descriptor = getDescriptor(owner, key); eval("var owner = second"); define(owner, key, descriptor); }\nrebind("a");\nvar s = second.a; eval(s);',
  // A key object converts to a different key each time.
  prelude+'let conversions = 0; const key = {toString() { return conversions++ ? "b" : "a"; }};\nfor (const owner of [first]) { const descriptor = getDescriptor(owner, key); define(owner, key, descriptor); }\nvar s = first.b; eval(s);',
  // A Proxy owner's trap answers with another key's descriptor.
  prelude+'const proxy = new Proxy(first, {getOwnPropertyDescriptor(target, key) { return Reflect.getOwnPropertyDescriptor(target, key === "a" ? "b" : key); }});\nfor (const owner of [proxy]) for (const key of ["a"]) { const descriptor = getDescriptor(owner, key); define(owner, key, descriptor); }\nvar s = first.a; eval(s);',
 ];
 const actual=evaluatedByNode(sources);
 const results=[];
 for(const [index,source] of sources.entries()){const choices=await proposedAfterRounds(source);results.push({source,covered:choices===null||actual[index]!.every(value=>!!choices?.includes(value))});}
 expect(results).toEqual(sources.map(source=>({source,covered:true})));
 expect(actual).toEqual([['fa;'],['fa;'],['sa;'],['fa;'],['fa;'],['fa;'],['fb;']]);
});

test('the restoring loop over many keys analyses exactly and quickly',async()=>{
 const source=loop('Object.getOwnPropertyDescriptor','Object.defineProperty',2,600,true),started=performance.now();
 const choices=await proposedAfterRounds(source);
 expect(choices&&[...choices].sort()).toEqual(['o1k0;','x;']);
 expect(performance.now()-started).toBeLessThan(20_000);
});

/* An object literal defines its members in order on a fresh object no code
 * can reach before it completes (ES2026 13.2.5.4-13.2.5.5), so a member
 * with a literal name replaces what an earlier spread copied under that
 * name; the spread still gets the value (its getter runs). A spread after
 * the member may replace it in turn. */
test('a later literal member replaces what a spread copied',async()=>{
 const sources=[
  'var d = {...{value: "a;", writable: true}, value: "x;"}; var s = d.value; eval(s);',
  'var d = {value: "x;", ...{value: "a;"}}; var s = d.value; eval(s);',
  'var d = {value: "x;", ...{other: "a;"}}; var s = d.value; eval(s);',
  'var s = "no;"; var d = {...{get value() { s = "ran;"; return 1; }}, value: 2}; eval(s);',
  'var d = {...{value: "a;"}, get value() { return "g;"; }}; var s = d.value; eval(s);',
  'var d = {...{value: "a;"}, value() { return "m;"; }}; var s = d.value(); eval(s);',
  'var value = "h;"; var d = {...{value: "a;"}, value}; var s = d.value; eval(s);',
  'var d = {...{["__proto__"]: "a;", value: "a;"}, __proto__: {}}; var s = d.value; eval(s);',
  'var key = "value"; var d = {...{value: "a;"}, [key]: "c;"}; var s = d.value; eval(s);',
 ];
 const actual=evaluatedByNode(sources);
 expect(actual).toEqual([['x;'],['a;'],['x;'],['ran;'],['g;'],['m;'],['h;'],['a;'],['c;']]);
 const results=[];
 for(const [index,source] of sources.entries()){const choices=await proposedAfterRounds(source);results.push({source,covered:!!choices&&actual[index]!.every(value=>choices.includes(value))});}
 expect(results).toEqual(sources.map(source=>({source,covered:true})));
 expect(await proposedAfterRounds(sources[0]!)).toEqual(['x;']);
});
