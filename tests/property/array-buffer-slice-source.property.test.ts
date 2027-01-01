import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* ArrayBuffer.prototype.slice and SharedArrayBuffer.prototype.slice (ES2026
 * 25.1.6.7, 25.2.5.6) validate their receiver, convert start and end
 * (ToIntegerOrInfinity), construct through SpeciesConstructor(O, default):
 * Get(O, "constructor") (undefined selects the default, a non-Object is a
 * TypeError), then its @@species (undefined or null selects the default, a
 * non-constructor is a TypeError), and Construct(C, « newLen »). The object
 * constructed must be a buffer of the same kind that is not O and is long
 * enough, or the call throws a TypeError. So the result is exactly what
 * that construction returns, and every other outcome is a TypeError or what
 * the program's code throws. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({});context.eval=(text:unknown)=>{sources.push(text);};
 try{vm.runInContext(source,context);}catch{return null;}
 return sources.length===1&&typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source),{host:'runtime',roots:['source.js']})[0]?.choices??null;

// Each case sets `a` (and the species it selects) before the slice; `M` is a
// subclass whose instances the observation distinguishes.
const CASES:readonly string[]=[
 'var a = new ArrayBuffer(8);',
 'var a = new ArrayBuffer(8); a.constructor = undefined;',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: undefined };',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: null };',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: M };',
 'var a = new ArrayBuffer(8); a.constructor = M;',
 'var a = new M(8);',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: function (n) { return new M(n); } };',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: function () { return a; } };',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: function () { return {}; } };',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: function () { return new ArrayBuffer(1); } };',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: 1 };',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: {} };',
 'var a = new ArrayBuffer(8); a.constructor = 1;',
 'var a = new ArrayBuffer(8); a.constructor = { [Symbol.species]: function () { throw "thrown"; } };',
 'var a = new ArrayBuffer(8); Object.defineProperty(a, "constructor", { get: function () { throw "getter"; } });',
];
const SLICES:readonly string[]=['a.slice(2, 6)','ArrayBuffer.prototype.slice.call(a, 2)','a.slice({ valueOf: function () { return 2; } })'];

// Each outcome is named by a literal: the flow-insensitive analysis does not
// narrow `e` inside a conditional, so `typeof e === "string" ? e : ...`
// would carry every thrown value into the string.
const CAUGHT='e === "thrown" ? "thrown" : e === "getter" ? "getter" : e === "converted" ? "converted" : e instanceof TypeError ? "TypeError" : "other"';
function source(setup:string,slice:string):string {
 return `class M extends ArrayBuffer {}\n${setup}\nvar r;\ntry { var b = ${slice}; r = Object.prototype.toString.call(b) + (b instanceof M ? " M" : ""); } catch (e) { r = ${CAUGHT}; }\neval(JSON.stringify(r) + ";");\n`;
}

test('ArrayBuffer slice gives its species construction or the errors it throws',()=>{
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 for(const setup of CASES)for(const slice of SLICES){
  const text=source(setup,slice),expected=oracle(text),admitted=choices(text);
  if(expected===null||!admitted?.includes(expected))mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
},900_000);

/* A receiver that is no ArrayBuffer (a SharedArrayBuffer, an ordinary
 * object, a TypedArray) throws a TypeError before any conversion: start's
 * valueOf never runs. (`e instanceof TypeError` is not decided for a native
 * error object, an open item, so "other" may be admitted beside it.) */
test('ArrayBuffer slice of another receiver is a TypeError',()=>{
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 for(const receiver of ['new SharedArrayBuffer(8)','({})','new Int8Array(8)','1']){
  const text=`var a = ${receiver};\ntry { ArrayBuffer.prototype.slice.call(a, { valueOf: function () { throw "converted"; } }); } catch (e) { eval((${CAUGHT}) + ";"); }\n`;
  const expected=oracle(text),admitted=choices(text);
  if(expected===null||!admitted?.includes(expected)||admitted.includes('converted;'))mismatches.push({text,expected,admitted});
 }
 expect(mismatches).toEqual([]);
},900_000);

/* Without a species override the result is an ArrayBuffer exactly (the
 * conversion is observed directly: a thrown TypeError, possible for a
 * detached or short buffer, never reaches it). */
test('the default species constructs an ArrayBuffer',()=>{
 const mismatches:{text:string;expected:string|null;admitted:readonly string[]|null}[]=[];
 for(const setup of CASES.slice(0,4))for(const slice of SLICES){
  const text=`${setup}\neval(Object.prototype.toString.call(${slice}) + ";");\n`,expected=oracle(text),admitted=choices(text);
  if(expected===null||admitted?.length!==1||admitted[0]!==expected)mismatches.push({text,expected,admitted});
 }
 const shared='var a = new SharedArrayBuffer(8);\neval(Object.prototype.toString.call(a.slice(2, 6)) + ";");\n',expected=oracle(shared),admitted=choices(shared);
 if(expected===null||admitted?.length!==1||admitted[0]!==expected)mismatches.push({text:shared,expected,admitted});
 expect(mismatches).toEqual([]);
},900_000);
