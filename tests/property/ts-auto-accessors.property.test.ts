import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript auto-accessors (`accessor a = v`). Each owns a private storage
 * field holding its value, initialized in field order, and a getter and
 * setter on the prototype (or the constructor, when static) that read and
 * write that field on the receiver: no own property, a non-enumerable,
 * configurable accessor named `get a` / `set a`, and a TypeError for a
 * receiver without the storage. A private auto-accessor is a private
 * accessor. Partitions: instance, static, private and computed names, a
 * derived class, field order with ordinary fields, a generic class, and a
 * foreign receiver. The compiled program must print what Node prints for
 * the TypeScript transpilation; the stress is a class of 64 auto-accessors. */

const many=Array.from({length:64},(_,index)=>`accessor m${index} = ${index};`).join(' ');
const source=`
class A { accessor a = 1; }
const a = new A(); a.a = a.a + 1;
const descriptor = Object.getOwnPropertyDescriptor(A.prototype, "a")!;
console.log("instance:" + a.a + ":" + Object.keys(a).length + ":" + descriptor.enumerable + descriptor.configurable + ":" + descriptor.get!.name + "," + descriptor.set!.name + ":" + descriptor.get!.length + descriptor.set!.length);
class S { static accessor count = 3; }
S.count++;
console.log("static:" + S.count + ":" + Object.keys(S).length + ":" + typeof Object.getOwnPropertyDescriptor(S, "count")!.get);
class P { accessor #secret = "s"; reveal() { this.#secret += "!"; return this.#secret; } }
console.log("private:" + new P().reveal() + ":" + Object.getOwnPropertyNames(P.prototype).join(","));
const key = "dynamic";
class C { accessor [key] = 7; }
console.log("computed:" + (new C() as any).dynamic + ":" + Object.getOwnPropertyNames(C.prototype).join(","));
class Base { accessor b = "base"; }
class Derived extends Base { accessor d = this.b + "-derived"; }
const derived = new Derived(); derived.b = "changed";
console.log("derived:" + derived.d + ":" + derived.b + ":" + Object.keys(derived).length);
class Order { first = 1; accessor second = this.first + 1; third = this.second + 1; }
console.log("order:" + JSON.stringify(new Order()) + ":" + new Order().second);
class Box<T> { accessor value: T; constructor(value: T) { this.value = value; } }
console.log("generic:" + new Box(5).value + new Box("s").value);
let foreign = "none";
try { Object.getOwnPropertyDescriptor(A.prototype, "a")!.get!.call({}); } catch (error) { foreign = (error as Error).constructor.name; }
console.log("foreign:" + foreign);
class Many { ${many} }
const m = new Many(); m.m63 = m.m63 + m.m0 + 1;
console.log("stress:" + m.m63 + ":" + Object.keys(m).length + ":" + Object.getOwnPropertyNames(Many.prototype).length);
`;

test('auto-accessors are private storage behind a getter and setter',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-auto-accessors-'));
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
