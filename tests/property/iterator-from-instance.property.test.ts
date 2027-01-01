import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {evaluatedByNode} from './eval-rounds';

/* Iterator.from(O) (ES2026 27.1.3.2.1) returns the iterator itself when
 * OrdinaryHasInstance(%Iterator%, iterator) holds, that is when
 * %Iterator.prototype% is on its prototype chain, and otherwise a fresh
 * %WrapForValidIteratorPrototype% wrapper. The chain decides which; an
 * own `tag` property tells them apart (the wrapper has none). An instance a
 * subclass of Iterator constructs is OrdinaryCreateFromConstructor(NewTarget,
 * %Iterator.prototype%) (27.1.3.1): an ordinary object with no own
 * property, which inherits %Iterator.prototype% through its class. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source))[0]?.choices??null;

const iterators:readonly string[]=[
 '({next() { return {done: true}; }})',
 'Object.create(Object.create(null, {next: {value() { return {done: true}; }}}))',
 'Object.create(Iterator.prototype, {next: {value() { return {done: true}; }}})',
 'new (class extends Iterator { next() { return {done: true}; } })()',
 '[1].values()',
 '"ab"[Symbol.iterator]()',
 'new Map().keys()',
 'new Set().entries()',
 '/a/g[Symbol.matchAll]("a")',
 '[1].values().map(function (x) { return x; })',
 'Iterator.from({next() { return {done: true}; }})',
];

test('Iterator.from returns the iterator exactly when it inherits %Iterator.prototype%',()=>{
 const sources=iterators.map(iterator=>`var o = ${iterator};\no.tag = "own";\nvar s = Iterator.from(o).tag + ";";\neval(s);\n`);
 const expected=evaluatedByNode(sources);
 for(const [index,source] of sources.entries())expect({source,admitted:choices(source)}).toEqual({source,admitted:expected[index]});
},900_000);

// A prototype the program may change keeps both answers possible.
test('a chain the program may change keeps both results',()=>{
 const source='var o = {next() { return {done: true}; }};\no.tag = "own";\nvar r = Iterator.from(o).tag;\nObject.setPrototypeOf(o, Iterator.prototype);\nvar s = r + ";";\neval(s);\n';
 expect(evaluatedByNode([source])).toEqual([['undefined;']]);
 const admitted=choices(source);
 expect(admitted===null||admitted.includes('undefined;')).toBe(true);
 const later='var o = {next() { return {done: true}; }};\no.tag = "own";\nObject.setPrototypeOf(o, Iterator.prototype);\nvar s = Iterator.from(o).tag + ";";\neval(s);\n';
 expect(evaluatedByNode([later])).toEqual([['own;']]);
 const found=choices(later);
 expect(found===null||found.includes('own;')).toBe(true);
},900_000);
