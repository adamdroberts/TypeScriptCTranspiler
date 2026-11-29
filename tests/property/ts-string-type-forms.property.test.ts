import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript template literal types (`hello ${string}`, `id-${number}`)
 * are strings at run time, as is a union of them with string literals.
 * Partitions: a variable, a generic return, an array element, a field and a
 * union member. The
 * compiled program must print what Node prints for the TypeScript
 * transpilation; the stress is a union of 64 template literal types. */

const union=Array.from({length:64},(_,index)=>`\`k${index}-\${number}\``).join(' | ');
const source=`
type Greeting = \`hello \${string}\`;
const g: Greeting = "hello world";
console.log("template:" + g.length + g.toUpperCase());
function prefixed<T extends string>(value: T): \`pre-\${T}\` { return \`pre-\${value}\`; }
const p = prefixed("abc");
console.log("generic:" + p + p.length);
type Handler = \`on\${"Click" | "Key"}\`;
const events: Handler[] = ["onClick", "onKey"];
console.log("array:" + events.join(",") + events[0]!.slice(2));
class Holder { id: \`id-\${number}\` = "id-7"; }
console.log("field:" + new Holder().id);
function pick(flag: boolean): Greeting | "plain" { return flag ? "hello x" : "plain"; }
console.log("union:" + pick(true) + pick(false));
type Keys = ${union};
const key: Keys = "k63-5";
console.log("stress:" + key + key.length);
`;

test('template literal types are strings',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-string-types-'));
 try{
  const referenceFile=path.join(temporary,'reference.cjs');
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
