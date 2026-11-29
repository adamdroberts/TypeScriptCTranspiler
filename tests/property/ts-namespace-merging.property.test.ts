import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript namespaces merged with another declaration of the same name.
 * A namespace merged with a function, an enum or another namespace shares
 * that declaration's binding (one `var` in a Script); a namespace merged
 * with a class adds its exports to the class itself and declares no `var`
 * (a class is a lexical binding, so a `var` of its name would conflict).
 * Each program runs as a Script and as a module (exported declarations).
 * Partitions: function, class, enum and namespace merges, a split enum and a
 * namespace alias. The compiled program must print what Node prints for the
 * TypeScript transpilation; the stress is a class merged with 64 namespace
 * declarations. */

const stress=Array.from({length:64},(_,index)=>`namespace Merged { export const v${index} = ${index}; }`).join('\n');
function program(exported:boolean):string{
 const e=exported?'export ':'';
 return `
${e}function greet(name: string) { return greet.prefix + name; }
${e}namespace greet { export const prefix = "hi "; }
console.log("function:" + greet("a"));
${e}class Shape { constructor(public n: number) {} }
${e}namespace Shape { export function unit() { return new Shape(1); } export const sides = 4; }
console.log("class:" + Shape.unit().n + Shape.sides + (Shape.unit() instanceof Shape));
${e}enum Level { Low = 1, High = 3 }
${e}namespace Level { export function parse(s: string): Level { return s === "high" ? Level.High : Level.Low; } }
console.log("enum:" + Level.parse("high") + Level[1]);
${e}enum Split { X = 1 }
${e}enum Split { Y = 2 }
console.log("split-enum:" + Split.X + Split.Y + Object.keys(Split).join(","));
${e}namespace Outer.Inner { export const deep = "deep"; }
import alias = Outer.Inner;
console.log("alias:" + alias.deep);
${e}class Merged { static base = "m"; }
${stress.split('\n').map(line=>e+line).join('\n')}
console.log("stress:" + Merged.base + Merged.v0 + Merged.v63 + Object.keys(Merged).length);
`;
}

for(const exported of [false,true])test(`namespaces merge with functions, classes and enums (${exported?'module':'script'})`,async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-namespace-merging-'));
 try{
  const source=program(exported),referenceFile=path.join(temporary,'reference.cjs');
  await fs.writeFile(referenceFile,ts.transpileModule(source,{compilerOptions:{target:ts.ScriptTarget.ES2022,module:ts.ModuleKind.CommonJS}}).outputText);
  const reference=nodeReferenceSync(['node',referenceFile],{stdout:'pipe',stderr:'pipe',timeout:30_000});
  expect({exitCode:reference.exitCode,stderr:reference.stderr.toString()}).toEqual({exitCode:0,stderr:''});
  const entry=path.join(temporary,'main.ts'),output=path.join(temporary,'program'),diagnostics:string[]=[];
  await fs.writeFile(entry,source);
  const result=await compile({entry,output,buildDir:path.join(temporary,'build'),diagnosticWriter:message=>diagnostics.push(message)});
  expect({exitCode:result.exitCode,diagnostics:diagnostics.join('')}).toEqual({exitCode:0,diagnostics:''});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:30_000});
  expect({exitCode:native.exitCode,stderr:native.stderr.toString()}).toEqual({exitCode:0,stderr:''});
  expect(native.stdout.toString()).toBe(reference.stdout.toString());
 }finally{await fs.rm(temporary,{recursive:true,force:true});}
},600_000);
