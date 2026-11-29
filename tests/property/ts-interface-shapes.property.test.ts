import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript interfaces in typed code. An interface whose members are all
 * required identifier-named properties is a generated struct; any other
 * interface (an optional property, a method or optional method, an index,
 * call or construct signature, or one extending such an interface) describes
 * an ordinary object, held as a dynamic value. Every object also has
 * Object.prototype's `constructor` (20.1.3.1), so typed code may read
 * `this.constructor.name`. Each partition prints, and the compiled program
 * must print what Node prints for the TypeScript transpilation; the stress
 * is an interface of 64 optional members. */

const stressMembers=Array.from({length:64},(_,index)=>`o${index}?: number;`).join(' ');
const source=`
interface Point { x: number; y: number }
const point: Point = { x: 1, y: 2 };
console.log("struct:" + (point.x + point.y));
interface Named { name: string; nick?: string }
const named: Named = { name: "n" };
console.log("optional:" + named.name + (named.nick ?? "-"));
interface Speaker { name: string; speak(): string; whisper?(): string }
const speaker: Speaker = { name: "cat", speak() { return "meow:" + this.name; } };
console.log("method:" + speaker.speak() + ":" + (speaker.whisper?.() ?? "silent"));
interface Bag { [key: string]: number }
const bag: Bag = { a: 1 }; bag.b = 2;
console.log("index:" + Object.keys(bag).join(",") + (bag.a + bag.b));
interface Loud extends Speaker { volume: number }
const loud: Loud = { name: "dog", volume: 3, speak() { return "woof" + this.volume; } };
console.log("extends:" + loud.speak());
interface Callable { (x: number): number; label?: string }
const double: Callable = (x: number) => x * 2;
console.log("call:" + double(4));
abstract class Shape { abstract area(): number; describe(): string { return this.constructor.name + ":" + this.area(); } }
class Square extends Shape { side: number; constructor(side: number) { super(); this.side = side; } area() { return this.side * this.side; } }
console.log("constructor:" + new Square(3).describe());
interface Many { ${stressMembers} }
const many: Many = { o0: 1, o63: 2 };
console.log("stress:" + ((many.o0 ?? 0) + (many.o63 ?? 0) + (many.o31 ?? 10)));
`;

test('interfaces a struct cannot hold are ordinary objects, and every object has a constructor',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-interface-'));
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
