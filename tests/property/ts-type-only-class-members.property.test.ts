import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript class members that are types only: a `declare` or abstract
 * field, an index signature, an optional method, a method or accessor
 * overload signature and an abstract method or accessor. TypeScript emits
 * nothing for them, so they define no field, own property or prototype
 * member: a `declare` field exists only once assigned, keeps an inherited
 * field's value when it redeclares it, and a `declare static` field is absent
 * from the constructor; an overloaded method is its implementation.
 * Partitions: plain, private-name and derived owners, an assignment in the
 * constructor, a static declaration, method overloads (instance, static,
 * derived, private-name owner, a method reference), abstract fields,
 * accessors and methods along a chain of abstract classes, index signatures
 * on a derived class, and the other type-only members. The compiled program must print what Node prints for
 * the TypeScript transpilation; the stress is a class of 64 declare fields. */

const many=Array.from({length:64},(_,index)=>`declare d${index}: number;`).join(' ');
const source=`
class Plain { declare tag: string; x = 1; }
console.log("plain:" + Object.keys(new Plain()).join(",") + ":" + ("tag" in new Plain()));
class Assigned { declare tag: string; x = 1; constructor() { this.tag = "t"; } }
console.log("assigned:" + Object.keys(new Assigned()).join(",") + ":" + new Assigned().tag);
class Priv { #p = 0; declare tag: string; x = 1; read() { return this.#p; } }
console.log("private:" + Object.keys(new Priv()).join(",") + ":" + ("tag" in new Priv()) + new Priv().read());
class Base { y = 2; }
class Derived extends Base { declare y: number; z = 3; }
console.log("derived:" + Object.keys(new Derived()).join(",") + ":" + new Derived().y);
class Static { declare static s: number; static t = 1; }
console.log("static:" + Object.keys(Static).join(",") + ":" + ("s" in Static));
class Members { [key: string]: unknown; maybe?(): string; f(x: number): number; f(x: string): string; f(x: any) { return x; } }
console.log("members:" + Object.keys(new Members()).length + ":" + Object.getOwnPropertyNames(Members.prototype).join(",") + ":" + new Members().f(3));
class Fmt { prefix = ">"; show(n: number): string; show(s: string): string; show(v: number | string): string { return this.prefix + typeof v + ":" + v; } static make(): Fmt; static make(p: string): Fmt; static make(p?: string): Fmt { const f = new Fmt(); if (p) f.prefix = p; return f; } }
const f = Fmt.make("#");
console.log("struct-overloads:" + f.show(1) + f.show("a") + Fmt.make().show(2));
class OverloadBase { base = 1; }
class Ext extends OverloadBase { get(i: number): number; get(k: string): string; get(x: number | string): number | string { return typeof x === "number" ? x * 2 : x + "!"; } }
console.log("derived-overloads:" + new Ext().get(4) + new Ext().get("k"));
abstract class Repo { abstract find(id: number): string; abstract find(name: string): string; describe() { return this.find(1) + this.find("n"); } }
class MemRepo extends Repo { find(id: number): string; find(name: string): string; find(x: number | string): string { return "<" + x + ">"; } }
console.log("abstract-overloads:" + new MemRepo().describe());
class OverloadPriv { #n = 3; scale(x: number): number; scale(x: string): string; scale(x: any): any { return typeof x === "number" ? x * this.#n : x.repeat(this.#n); } }
console.log("private-class-overloads:" + new OverloadPriv().scale(2) + new OverloadPriv().scale("ab"));
const callbacks = [1, 2].map(new Ext().get as (n: number) => number);
console.log("method-reference:" + callbacks.join(","));
abstract class Shape { abstract readonly sides: number; abstract get label(): string; color = "red"; describe() { return this.label + this.sides + this.color + ":" + Object.keys(this).join(","); } }
class Tri extends Shape { readonly sides = 3; get label() { return "tri"; } }
console.log("abstract-fields:" + new Tri().describe());
abstract class Middle extends Shape { abstract extra(): number; abstract extra2: string; total() { return this.extra() + this.sides; } }
class Concrete extends Middle { sides = 4; extra2 = "e"; get label() { return "c"; } extra() { return 10; } }
console.log("abstract-chain:" + new Concrete().total() + ":" + Object.keys(new Concrete()).join(","));
class Indexed { [key: string]: unknown; known = 1; }
class IndexedChild extends Indexed { [key: string]: unknown; more = 2; }
console.log("index-signature:" + Object.keys(new IndexedChild()).join(","));
class Many { ${many} x = 0; }
console.log("stress:" + Object.keys(new Many()).join(","));
`;

test('type-only class members define nothing',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-type-only-members-'));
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
