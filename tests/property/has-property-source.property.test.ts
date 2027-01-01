import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* `key in object` (ES2026 13.10.1) and Reflect.has (28.1.9) convert the key
 * with ToPropertyKey and call the object's [[HasProperty]]: an ordinary
 * object answers from its own property or, failing that, its prototype's
 * (OrdinaryHasProperty, 10.1.7.1), a Proxy calls its has trap with the key
 * (10.5.7), and a primitive right operand throws a TypeError. Where the
 * analysis knows the key and every object on the chain, the answer is
 * exact. A property a constructor stores is covered only: its store runs in
 * another activation, so presence cannot order it before the query. */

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

const objects:readonly string[]=[
 '{a: 1, 2: "x"}',
 'Object.create({a: 1})',
 'Object.create(Object.create(null, {b: {value: 1}}))',
 'Object.create(null)',
 '["p", "q"]',
 'new String("ab")',
 'function f() {}',
 'class C { m() {} }',
 'new (class { constructor() { this.a = 1; } m() {} })()',
 '{get a() { return 1; }, [Symbol.iterator]: 1}',
 'new Proxy({a: 1}, {})',
 'new Proxy({}, {has(t, k) { return k === "b"; }})',
];
const keys:readonly string[]=['"a"','"b"','"2"','2','1','"length"','"toString"','"prototype"','"m"','"constructor"','Symbol.iterator','{toString() { return "a"; }}'];

test('key in object and Reflect.has answer from the chain',()=>{
 for(const object of objects)for(const key of keys)for(const form of ['in','Reflect.has']){
  const test=form==='in'?`(${key}) in o`:`Reflect.has(o, ${key})`;
  const text=`var o = ${object.startsWith('function')||object.startsWith('class')?`(${object})`:object};\neval((${test}) + ";");\n`;
  const expected=oracle(text);
  if(expected===null)continue;
  const admitted=choices(text);
  if(object.includes('this.a = 1'))expect({text,covered:admitted===null||admitted.includes(expected)}).toEqual({text,covered:true});
  else expect({text,admitted}).toEqual({text,admitted:[expected]});
 }
},900_000);

test('deletes, later stores and unknown keys stay covered',()=>{
 for(const statement of ['delete o.a;','o.b = 1;','delete o.a; o.a = 2;','if (Math.random() < 2) delete o.a;'])for(const key of ['"a"','"b"','k']){
  const text=`var k = Math.random() < 2 ? "a" : "c";\nvar o = {a: 1};\n${statement}\neval((${key} in o) + ";");\n`;
  const expected=oracle(text);
  if(expected===null)continue;
  const admitted=choices(text);
  expect({text,covered:admitted===null||admitted.includes(expected)}).toEqual({text,covered:true});
 }
},900_000);

test('a primitive right operand throws',()=>{
 for(const operand of ['1','"ab"','null','undefined','Symbol()']){
  const text=`var s = "a;";\ntry { "length" in ${operand}; s = "b;"; } catch (e) { s = e.constructor === TypeError ? "c;" : "d;"; }\neval(s);\n`;
  expect(oracle(text)).toBe('c;');
  const admitted=choices(text);
  expect({operand,covered:admitted===null||admitted.includes('c;')}).toEqual({operand,covered:true});
 }
},900_000);

test('a deep prototype chain answers exactly',()=>{
 const text=`var o = {deep: 1};\n${Array.from({length:128},()=>'o = Object.create(o);').join('\n')}\neval(("deep" in o) + ";" + ("none" in o) + ";");\n`;
 expect(oracle(text)).toBe('true;false;');
 expect(choices(text)).toEqual(['true;false;']);
},900_000);
