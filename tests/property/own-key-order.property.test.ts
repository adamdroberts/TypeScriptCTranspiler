import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* OrdinaryOwnPropertyKeys (ES2026 10.1.11.1) lists an ordinary object's
 * array-index keys in ascending numeric order, then its String keys in
 * property creation order, then its Symbol keys in creation order.
 * Object.keys, values and entries (EnumerableOwnProperties, 7.3.23),
 * Object.getOwnPropertyNames and Reflect.ownKeys build their arrays in that
 * order. An object literal creates its keys in source order before any
 * later store, so the positions of its keys, and of one key a later store
 * adds, are decided: those arrays' elements, and their join, are exact.
 * Keys whose relative order the analysis cannot decide (several later
 * stores, a delete) need only be covered. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 try{vm.runInContext(source,context);}catch{return null;}
 return typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source))[0]?.choices??null;

/* A small deterministic generator (xorshift) keeps the partitions compact
 * and reproducible. */
function generator(seed:number):()=>number {
 let state=seed>>>0||1;
 return ()=>{state^=state<<13;state>>>=0;state^=state>>>17;state^=state<<5;state>>>=0;return state/0x100000000;};
}
const pool=['a','b','c','z','10','2','0','x1','$'];
const member=(key:string,value:number,accessor:boolean):string=>{
 const name=/^\d+$/.test(key)?key:/^[a-z$][a-z0-9$]*$/i.test(key)?key:JSON.stringify(key);
 return accessor?`get ${name}() { return ${value}; }`:`${name}: ${value}`;
};
const projections:readonly [string,(o:string)=>string][]=[
 ['keys',o=>`Object.keys(${o})`],
 ['values',o=>`Object.values(${o})`],
 ['entries',o=>`Object.entries(${o})`],
 ['names',o=>`Object.getOwnPropertyNames(${o})`],
 ['own',o=>`Reflect.ownKeys(${o})`],
];

test('an object literal\'s key arrays are in creation order',()=>{
 const random=generator(20270101);
 for(let round=0;round<160;round++){
  const size=Math.floor(random()*5),keys:string[]=[];
  for(let index=0;index<size;index++)keys.push(pool[Math.floor(random()*pool.length)]!);
  const accessors=keys.map(()=>random()<0.2);
  // 0: literal only; 1: one later store of a new key; 2: two later stores;
  // 3: a delete of a literal key and its re-creation.
  const later=Math.floor(random()*4);
  const statements:string[]=[];
  const added=pool.filter(key=>!keys.includes(key));
  if(later===1||later===2)for(let index=0;index<later&&index<added.length;index++)statements.push(`o[${JSON.stringify(added[index])}] = ${20+index};`);
  if(later===3&&keys.length)statements.push(`delete o[${JSON.stringify(keys[0])}];`,`o[${JSON.stringify(keys[0])}] = 30;`);
  const [label,project]=projections[Math.floor(random()*projections.length)]!;
  const observe=random()<0.5?`${project('o')}.join()`:`${project('o')}[${Math.floor(random()*3)}]`;
  const text=`var o = {${keys.map((key,index)=>member(key,index,accessors[index]!)).join(', ')}};\n${statements.join('\n')}${statements.length?'\n':''}eval(${observe} + ";");\n`;
  const expected=oracle(text);
  if(expected===null)continue;
  const admitted=choices(text);
  const decided=later===0||later===1&&added.length>0;
  if(decided)expect({text,label,admitted}).toEqual({text,label,admitted:[expected]});
  else expect({text,label,covered:admitted===null||admitted.includes(expected)}).toEqual({text,label,covered:true});
 }
},900_000);

test('an array literal lists its indices, then length',()=>{
 for(const [observe,expected] of [
  ['Object.keys(a).join()','0,1,2;'],
  ['Object.getOwnPropertyNames(a).join()','0,1,2,length;'],
  ['Object.entries(a).join()','0,x,1,y,2,z;'],
  ['Object.keys(a)[2]','2;'],
 ] as const){
  const text=`var a = ["x", "y", "z"];\neval(${observe} + ";");\n`;
  expect(oracle(text)).toBe(expected);
  expect({observe,admitted:choices(text)}).toEqual({observe,admitted:[expected]});
 }
},900_000);

test('objects of different key counts keep each position\'s absence',()=>{
 const text='var o = Math.random() < 2 ? {a: 1} : {b: 1, c: 2};\nvar k = Object.keys(o);\neval(k[1] + ";");\n';
 expect(oracle(text)).toBe('undefined;');
 const admitted=choices(text);
 expect(admitted===null||admitted.includes('undefined;')).toBe(true);
 expect(admitted===null||admitted.every(choice=>['undefined;','c;'].includes(choice))).toBe(true);
},900_000);

/* PropertyDefinitionEvaluation (13.2.5.5) defines each member through
 * [[DefineOwnProperty]]: a later data definition of a key replaces an
 * earlier one, a later accessor an earlier data property, a later getter
 * (setter) an earlier getter (setter). Each data initializer still runs. */
test('a literal\'s later definition of a key replaces an earlier one',()=>{
 const kinds=['data','get','set'] as const;
 const sequences:(typeof kinds[number])[][]=[[]];
 for(let depth=0;depth<3;depth++)for(const sequence of [...sequences])if(sequence.length===depth)for(const kind of kinds)sequences.push([...sequence,kind]);
 for(const sequence of sequences)if(sequence.length){
  const members=sequence.map((kind,index)=>kind==='data'?`a: (s += "${index}", "v${index}")`:kind==='get'?`get a() { return "g${index}"; }`:`set a(v) { s += "w${index}"; }`);
  const text=`var s = "";\nvar o = {${members.join(', ')}, b: 1};\neval(s + ";" + o.a + ";" + Object.keys(o).join() + ";");\n`;
  const expected=oracle(text);
  expect(expected).not.toBeNull();
  expect({text,admitted:choices(text)}).toEqual({text,admitted:[expected!]});
 }
},900_000);

test('a deep literal joins exactly',()=>{
 const names=Array.from({length:64},(_,index)=>index%2?'k'+index:String(63-index));
 const text=`var o = {${names.map((name,index)=>`${name}: ${index}`).join(', ')}};\neval(Object.keys(o).join() + ";");\n`;
 const expected=oracle(text);
 expect(expected).not.toBeNull();
 expect(choices(text)).toEqual([expected!]);
},900_000);
