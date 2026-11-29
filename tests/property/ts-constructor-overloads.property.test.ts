import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript constructor overloads. Overload signatures have no body: the
 * class's constructor is the implementation (the declaration with a body),
 * on a generated-struct class and on a class evaluated as a class
 * definition (a derived class, a class with private names, a class
 * expression) alike. The compiled program must print what Node prints for
 * the TypeScript transpilation; the stress is a constructor with 64
 * overload signatures. */

const overloads=Array.from({length:64},(_,index)=>`constructor(a: ${index%2?'string':'number'}, tag: ${index});`).join(' ');
const source=`
class Point { x: number; y: number; constructor(x: number, y: number); constructor(xy: [number, number]); constructor(a: number | [number, number], b?: number) { if (Array.isArray(a)) { this.x = a[0]; this.y = a[1]; } else { this.x = a; this.y = b!; } } }
console.log("struct:" + new Point(1, 2).y + new Point([3, 4]).x);
class Base {}
class Derived extends Base { v: string; constructor(s: string); constructor(n: number); constructor(x: string | number) { super(); this.v = String(x) + "!"; } }
console.log("derived:" + new Derived("a").v + new Derived(2).v);
class Priv { #p: number; constructor(); constructor(n: number); constructor(n = 9) { this.#p = n; } get p() { return this.#p; } }
console.log("private:" + new Priv().p + new Priv(4).p);
const Expr = class { w: number; constructor(); constructor(w: number); constructor(w = 1) { this.w = w; } };
console.log("expression:" + new Expr().w + new Expr(5).w);
class Many { v: string; ${overloads} constructor(a: string | number, tag: number) { this.v = String(a) + ":" + tag; } }
console.log("stress:" + new Many("s", 63).v + new Many(1, 0).v);
`;

test('a class constructor with overloads is its implementation',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-constructor-overloads-'));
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
