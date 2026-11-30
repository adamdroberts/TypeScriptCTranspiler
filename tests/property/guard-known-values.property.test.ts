import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Each program ends with eval("print('" + w + "')"), so the eval's finite
 * choices are exactly the values the analysis lets reach the global `w`.
 * An opaque effect (a conversion the analysis cannot follow) calls the
 * escaped setW with an unknown value and leaves no finite choice; a
 * conversion the analysis wrongly thinks can run adds 'converted'.
 *
 * Literal refinement: a guarded `1 / x` runs ToNumber(x) only where the
 * guard leaves x possibly non-zero. Every combination of test form
 * (`===`/`!==`, optionally under `!`) and consumer (`||`/`&&` right operand,
 * `if` arms, `?:` arms) is generated, and whether the hostile object's
 * valueOf runs is taken from executing the same function here. A form that
 * never converts must leave `w` exactly '1'; one that converts must keep
 * 'converted'.
 *
 * Self-feeding guard: a branch whose String concatenation is stored as an
 * Array's length and read back by its own guard (Test262's isWritable on
 * `length`) has a guard already satisfiable by known values; it must run
 * instead of being sealed as unknown.
 *
 * Native prototypes: the instances of the constructors whose prototype
 * object stays native inherit that intrinsic (a constructor's `prototype`
 * is its own non-configurable property), so converting them runs no
 * program code. */

const tests=[{text:'x === 0',zero:true},{text:'x !== 0',zero:false},{text:'!(x === 0)',zero:false},{text:'!(x !== 0)',zero:true}] as const;
const consumers=[
 {name:'or',build:(test:string)=>`return (${test}) || 1 / x > 0;`,runsWhen:false},
 {name:'and',build:(test:string)=>`return (${test}) && 1 / x > 0;`,runsWhen:true},
 {name:'if-then',build:(test:string)=>`if (${test}) return 1 / x > 0; return true;`,runsWhen:true},
 {name:'if-else',build:(test:string)=>`if (${test}) return true; else return 1 / x > 0;`,runsWhen:false},
 {name:'conditional-true',build:(test:string)=>`return (${test}) ? 1 / x > 0 : true;`,runsWhen:true},
 {name:'conditional-false',build:(test:string)=>`return (${test}) ? true : 1 / x > 0;`,runsWhen:false},
] as const;

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-guard-known-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}

const prelude="var w = '1';\nfunction setW(value) { w = value; }\n";
const finish="\neval(\"print('\" + w + \"')\");\n";

test('literal refinements follow both sides of a guard',async()=>{
 for(const form of tests)for(const consumer of consumers){
  const body=consumer.build(form.text);
  // Oracle: does the hostile object's valueOf run for this guarded form?
  let converted=false;
  new Function('x',body)({valueOf(){converted=true;return 0;}});
  // A hostile object is never 0, so the test is true exactly when it
  // asserts non-zero; the conversion runs when the consumer's arm runs.
  expect({form:form.text,consumer:consumer.name,converted}).toEqual({form:form.text,consumer:consumer.name,converted:(!form.zero)===consumer.runsWhen});
  const source=prelude+"var hostile = { valueOf: function () { w = 'converted'; return 0; } };\n"+
   `function guarded(x) { ${body} }\n[hostile, 0, -0, 5].forEach(function (x) { guarded(x); });`+finish;
  const result=await choices(source);
  expect({form:form.text,consumer:consumer.name,result}).toEqual({form:form.text,consumer:consumer.name,result:converted?["print('1')","print('converted')"]:["print('1')"]});
 }
},600_000);

test('a guard satisfied by known values runs the branch that feeds it',async()=>{
 const source=prelude+`var limit = Math.pow(2, 32) - 1;
function writable(target, name, value) {
  var fallback = limit;
  var next = value || fallback;
  var previous = target[name];
  if (arguments.length < 3 && next === previous) next = next + "2";
  try { target[name] = next; } catch (error) { if (!(error instanceof RangeError)) throw error; }
  return target[name] === next;
}
writable([0, 1], "length");`+finish;
 const started=performance.now(),result=await choices(source);
 expect({result,fast:(performance.now()-started)/1000<60}).toEqual({result:["print('1')"],fast:true});
},300_000);

test('instances of constructors with a native prototype convert natively',async()=>{
 const source=prelude+`var buffer = new ArrayBuffer(8);
var instances = [new Date(0), new DataView(buffer), buffer, new SharedArrayBuffer(8), new WeakMap(), new WeakSet(), new WeakRef({}), new FinalizationRegistry(function () {})];
var text = '';
for (var i = 0; i < instances.length; i++) text += String(instances[i]);`+finish;
 expect(await choices(source)).toEqual(["print('1')"]);
},300_000);
