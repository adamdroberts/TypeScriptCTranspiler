import {afterAll,beforeAll,expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A call a type predicate guards passes its argument narrowed to the types
 * the predicate admits: in `!test(a) ? 0 : compare(a, b)` with `test` a
 * function returning `typeof v === "object"`, `compare` receives only the
 * objects among `a`'s values. When the predicate rejects every value, the
 * call never runs: its narrowed argument completes no value (typeof is
 * total, ES2026 13.5.3), and neither does any read of the callee's parameter
 * that only this call supplies.
 *
 * The Test262 harness's assert.deepEqual compares through exactly this
 * shape (compareIf with isOptional, isPrimitiveEquatable, isObjectEquatable
 * and the structural and iterable comparisons), and it is called with
 * primitives and with iterator result objects. Before, the narrowed argument
 * stayed empty, the seal made the object comparison's parameter reads
 * unknown values, and calling what they held ran unknown code at every call
 * site: the analysis of `deepEqual("x", "x")` did not terminate.
 *
 * Iterator result objects are ordinary (CreateIterResultObject, ES2026
 * 7.4.14: OrdinaryObjectCreate(%Object.prototype%), then "value" and "done"
 * as enumerable data properties): a for-in over one lists value and done.
 * That includes the results of %RegExpStringIteratorPrototype%.next and of
 * an Iterator Helper's next and return, whose "value" the native computes.
 *
 * Generated programs cross the compared operands (primitives, undefined,
 * null, literals, arrays, and the iterator results a String, Array, Map and
 * generator `next` returns) with the harness-shaped comparison. Each is
 * checked against the Node 26 reference: the comparison's eval must resolve
 * to "t;" or "f;" and include the one Node evaluates (the comparison's
 * result merges its recursive calls, so both may be proposed), and a for-in
 * over an iterator result must propose exactly Node's keys. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):unknown[][] {
 const driver='const vm=require("vm");const sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source,{eval:value=>{seen.push(value);}});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}
/** Every program's eval resolves to a subset of `domain` (exactly Node's
 * sources when `domain` is absent) that includes each source Node evaluates. */
function check(sources:readonly string[],domain?:readonly string[]):void {
 const actuals=evaluated(sources);
 for(const [index,source] of sources.entries()){
  const choices=proposed(source),actual=[...new Set(actuals[index]!.map(String))].sort();
  const found=choices.length?choices[0]:[];
  if(!domain){expect({source,found:found&&[...new Set(found)].sort()}).toEqual({source,found:actual});continue;}
  expect({source,missing:found===null?'unresolved':actual.filter(value=>!found.includes(value)),outside:found?.filter(value=>!domain.includes(value))??[]}).toEqual({source,missing:[],outside:[]});
 }
}

// Before this change the comparisons do not converge: they run until the
// step budget, so a bounded budget keeps that failure short.
let budget:string|undefined;
beforeAll(()=>{budget=process.env.TSC2C_SOURCE_ANALYSIS_BUDGET;process.env.TSC2C_SOURCE_ANALYSIS_BUDGET='3000000';});
afterAll(()=>{if(budget===undefined)delete process.env.TSC2C_SOURCE_ANALYSIS_BUDGET;else process.env.TSC2C_SOURCE_ANALYSIS_BUDGET=budget;});

// The harness's deepEqual._compare, reduced to its control structure.
const COMPARE=`function compareIf(a,b,test,compare,cache){return !test(a)?!test(b)?0:-1:!test(b)?-1:compare(a,b,cache);}
function isOptional(v){return v===undefined||v===null;}
function isPrimitive(v){return typeof v==="string"||typeof v==="number"||typeof v==="boolean";}
function isObject(v){return typeof v==="object"||typeof v==="function";}
function compareOptional(a,b){return a===b?1:-1;}
function comparePrimitive(a,b){return a===b?1:-1;}
function isIterable(v){return typeof v[Symbol.iterator]==="function";}
function compareIterable(a,b,cache){var x=a[Symbol.iterator](),y=b[Symbol.iterator]();for(;;){var p=x.next(),q=y.next();if(p.done||q.done)return p.done&&q.done?1:-1;if(compareEquality(p.value,q.value,cache)===-1)return -1;}}
function compareObject(a,b,cache){var ak=[],bk=[];for(var k in a)ak.push(k);for(var k in b)bk.push(k);if(ak.length!==bk.length)return -1;for(var i=0;i<ak.length;i++){if(compareEquality(ak[i],bk[i],cache)===-1)return -1;if(compareEquality(a[ak[i]],b[bk[i]],cache)===-1)return -1;}return compareIf(a,b,isIterable,compareIterable,cache)||1;}
function compareEquality(a,b,cache){return compareIf(a,b,isOptional,compareOptional)||compareIf(a,b,isPrimitive,comparePrimitive)||compareIf(a,b,isObject,compareObject,cache)||-1;}
function deepEqual(a,b){return compareEquality(a,b)===1;}
`;
const OPERANDS:readonly (readonly [string,string])[]=[
 ['"x"','"x"'],['"x"','"y"'],['1','1'],['undefined','"x"'],['null','null'],
 ['{v:"x"}','{v:"x"}'],['{v:"x"}','{v:"y"}'],['["x"]','["x"]'],
 ['"x"[Symbol.iterator]().next()','{value:"x",done:false}'],
 ['"ab"[Symbol.iterator]().next()','{value:"b",done:false}'],
 ['[1].values().next()','{value:1,done:false}'],
 ['new Map([[1,2]]).keys().next()','{value:1,done:false}'],
 ['(function*(){yield "x";})().next()','{value:"x",done:false}'],
];

test('a comparison whose predicates reject an operand never calls the guarded comparison',()=>{
 check(OPERANDS.map(([left,right])=>`${COMPARE}var s=deepEqual(${left},${right})?"t;":"f;";eval(s);`),['t;','f;']);
},600_000);

test('a for-in over an iterator result lists value and done',()=>{
 const results=['"x"[Symbol.iterator]().next()','"x"[Symbol.iterator]().next().value&&""[Symbol.iterator]().next()','[1].values().next()','new Map([[1,2]]).keys().next()','new Set([1]).values().next()',
  '(function*(){yield 1;})().next()','Iterator.from({next(){return {done:true,value:1};}}).return()',
  '"ab".matchAll(/a/g).next()','[1].values().map(v=>v).next()','[1,2].values().filter(v=>v>1).take(1).next()','[1].values().drop(0).return()'];
 check(results.map(result=>`for(const k in ${result})eval(k+";");`));
},600_000);

const depth=24;
test(`a comparison of objects nested ${depth} deep around an iterator result`,()=>{
 // Each level is compared structurally only (an ordinary object has no
 // @@iterator), so the comparison is linear in the depth; the leaf is a
 // String Iterator's result compared with a literal of the same shape.
 const nested=(leaf:string)=>'{v:'.repeat(depth)+leaf+'}'.repeat(depth);
 check([`${COMPARE}var s=deepEqual(${nested('"x"[Symbol.iterator]().next()')},${nested('{value:"x",done:false}')})?"t;":"f;";eval(s);`],['t;','f;']);
},600_000);
