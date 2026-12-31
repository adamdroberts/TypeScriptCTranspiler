import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {nodeReferenceSync} from './node-reference';

/* ToPrimitive (ES2026 7.1.1) calls an object's @@toPrimitive method with
 * one argument, the hint String "default", "number" or "string". Every
 * conversion with the same hint passes the same argument List, so the
 * analysis gives the method one return projection per hint, whatever the
 * number of conversions. A method that converts a fresh object of its own
 * kind (a recursive radix, say) therefore analyses in time independent of
 * the recursion depth, and each hint still selects its own result. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
/** What eval receives in each program, run by the Node reference. */
function evaluated(sources:readonly string[]):string[][] {
 const script='const fs=require("node:fs");const sources=JSON.parse(fs.readFileSync(0,"utf8"));fs.writeSync(1,JSON.stringify(sources.map(source=>{const seen=[];new Function("eval",source)(value=>{seen.push(value);});return seen;})));';
 const reference=nodeReferenceSync(['node','-e',script],{stdin:new TextEncoder().encode(JSON.stringify(sources)),stdout:'pipe',stderr:'pipe',timeout:120_000});
 expect({exitCode:reference.exitCode,stderr:reference.stderr.toString()}).toEqual({exitCode:0,stderr:''});
 return JSON.parse(reference.stdout.toString());
}

// A radix object whose @@toPrimitive converts a fresh radix object of
// depth - 1 with the number hint before answering, as a Number method's
// radix or a numeric operator converts it.
const RECURSIONS:readonly string[]=[
 '(255).toString(radix(depth - 1)) !== "ff"',
 'Number(radix(depth - 1)) !== 16',
 '+radix(depth - 1) !== 16',
 'Math.max(radix(depth - 1)) !== 16',
 'radix(depth - 1) * 1 !== 16',
];
function recursive(conversion:string,depth:number):string {
 return [
  'var s = "a;";',
  'const marker = {};',
  'function radix(depth) {',
  ' return {[Symbol.toPrimitive](hint) {',
  '  if (hint !== "number") throw marker;',
  `  if (depth > 0 && ${conversion}) throw marker;`,
  '  if (depth === 0) s = "b;";',
  '  return 16;',
  ' }};',
  '}',
  `(255).toString(radix(${depth}));`,
  'eval(s);',
 ].join('\n');
}

test('a recursive @@toPrimitive method analyses in time independent of its depth',()=>{
 for(const depth of [1,64,1200]){
  const sources=RECURSIONS.map(conversion=>recursive(conversion,depth));
  const actual=evaluated(sources),started=performance.now();
  const results=sources.map((source,index)=>{const choices=proposed(source)[0];
   return {source,covered:!!choices&&actual[index]!.every(value=>choices.includes(value))&&choices.every(value=>value==='a;'||value==='b;')};});
  expect(results).toEqual(sources.map(source=>({source,covered:true})));
  expect(performance.now()-started).toBeLessThan(20_000);
 }
});

test('each hint selects its own @@toPrimitive result',()=>{
 const object='const o = {[Symbol.toPrimitive](hint) { return hint === "string" ? "s;" : hint === "number" ? 1 : "d;"; }};';
 const sources=[
  `${object} eval(\`\${o}\`);`,
  `${object} eval(o + "");`,
  `${object} eval(+o === 1 ? "n;" : "x;");`,
 ];
 const actual=evaluated(sources);
 expect(sources.map(source=>({source,choices:proposed(source)}))).toEqual(sources.map((source,index)=>({source,choices:actual[index]!.map(value=>[value])})));
 // Conversions with different hints in one program: each site's proposal
 // covers what it evaluates.
 const mixed=`${object} eval(String(o)); eval(o + ""); eval(Number(o) === 1 ? "n;" : "x;");`;
 const choices=proposed(mixed),[values]=evaluated([mixed]);
 expect(values!.map((value,site)=>!!choices[site]?.includes(value))).toEqual(values!.map(()=>true));
});
