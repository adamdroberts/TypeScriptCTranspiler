import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A Proxy that reached a native is used by natives only through its internal
 * methods (ES2026 10.5.1-10.5.13): each trap receives the Proxy's target and
 * the operands the specification gives it, never an arbitrary native value,
 * and a native call of the Proxy passes argArray = CreateArrayFromList of
 * that native's arguments. Every later native call may do so, with the same
 * operands, so the analysis runs each trap once for all of them rather than
 * once per call site.
 *
 * Generated programs cross the trap kind (get/set/has/deleteProperty that
 * forward through Reflect, and an apply trap that calls its first argument)
 * with how many native calls follow the escape. Each trap stores the evaluated
 * source only through the program's own operands. Node evaluates "a;"; the
 * proposal must be exactly that, and the 128-call input must stay as cheap
 * as the 4-call one. */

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

const HANDLERS:readonly string[]=[
 '{get(o, k, r) { trace += "g"; return Reflect.get(o, k, r); }}',
 '{set(o, k, v, r) { trace += "s"; return Reflect.set(o, k, v, r); }}',
 '{has(o, k) { trace += "h"; return Reflect.has(o, k); }}',
 '{deleteProperty(o, k) { trace += "d"; return Reflect.deleteProperty(o, k); }}',
];
const program=(handler:string,calls:number,callable:boolean)=>[
 'var s = "a;", trace = "";',
 callable?'var p = new Proxy(function () {}, {apply(t, r, args) { trace += "c"; return typeof args[0] === "function" ? args[0]("a;") : 0; }});'
  :`var p = new Proxy({length: 1, 0: 1}, ${handler});`,
 callable?'new Promise(p);':'Array.prototype.indexOf.call(p, 1);',
 ...Array.from({length:calls},(_,index)=>`[${index}].map(function (v) { return v + 1; }).join("");`),
 'eval(s);',
].join('\n');

test('an escaped Proxy runs its traps with spec operands once for every later native call',()=>{
 const results:{source:string;actual:unknown[];choices:(readonly string[]|null)[]}[]=[];
 for(const callable of [false,true])for(const handler of callable?[HANDLERS[0]!]:HANDLERS)for(const calls of [1,4]){
  const source=program(handler,calls,callable);
  results.push({source,actual:evaluated(source),choices:proposed(source)});
 }
 expect(results).toEqual(results.map(({source,actual})=>({source,actual,choices:[actual as string[]]})));
});

test('128 native calls after the escape cost what 4 do',()=>{
 for(const callable of [false,true]){
  const small=program(HANDLERS[1]!,4,callable),large=program(HANDLERS[1]!,128,callable);
  let started=performance.now();proposed(small);const smallTime=performance.now()-started;
  started=performance.now();const choices=proposed(large);const largeTime=performance.now()-started;
  expect({callable,choices,bounded:largeTime<Math.max(5_000,40*smallTime)}).toEqual({callable,choices:[evaluated(large) as string[]],bounded:true});
 }
});
