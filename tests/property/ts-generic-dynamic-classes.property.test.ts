import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript type parameters and implements clauses on classes evaluated as
 * ECMAScript class definitions (a derived class, a class with private
 * names, a class expression). Both are types only: TypeScript erases them,
 * the ClassHeritage is the one extends expression (its type arguments
 * erased too), and explicit type arguments at `new` and calls are erased.
 * Partitions: a generic derived class, a generic base with type arguments
 * and a default type parameter, a generic static method, a generic class
 * expression with a private field, a generic subclass of Array,
 * constrained type parameters, implements on a derived, a private-name and
 * an expression class, a function whose `this` parameter is typed as such a
 * class (its instance is a dynamic value), `new` through an alias of a
 * generic class, and a generic mixin. The compiled program must
 * print what Node prints for the TypeScript transpilation; the stress is a
 * chain of 64 generic subclasses, each with a private field and an
 * implements clause. */

const depth=64;
const chain=Array.from({length:depth},(_,index)=>index===0
 ?`class L0<T> implements Level { #own = 0; constructor(public item: T) {} level(): number { return this.#own; } }`
 :`class L${index}<T> extends L${index-1}<T> implements Level { #own = ${index}; level(): number { return this.#own + super.level(); } }`).join('\n');
const source=`
interface Level { level(): number }
interface Sized { size(): number }
interface Named { name: string }
class A { base = 1; }
class B<T> extends A { v: T; constructor(v: T) { super(); this.v = v; } get(): T { return this.v; } }
console.log("derived-generic:" + (new B<number>(4).get() + new B(1).base));
class Base<T> { constructor(public item: T) {} show(): string { return "base:" + String(this.item); } }
class Child<T, U = string> extends Base<T> { #extra: U; constructor(item: T, extra: U) { super(item); this.#extra = extra; } both(): string { return this.show() + "/" + String(this.#extra); } static make<V>(v: V): Child<V> { return new Child<V, string>(v, "made"); } }
console.log("generic-base:" + new Child<number, boolean>(1, true).both() + ":" + Child.make<string>("s").both());
const Gen = class<T> { #v: T[] = []; push(v: T): this { this.#v.push(v); return this; } get count(): number { return this.#v.length; } };
console.log("generic-expression:" + new Gen<number>().push(1).push(2).count);
class Stack<T> extends Array<T> { peek(): T | undefined { return this[this.length - 1]; } }
const stack = new Stack<number>(); stack.push(4, 5);
console.log("generic-array:" + stack.peek() + ":" + stack.length + ":" + (stack instanceof Array));
class Pair<K extends string, V> { #k: K; constructor(k: K, private v: V) { this.#k = k; } entry(): [K, V] { return [this.#k, this.v]; } }
class Tagged<K extends string> extends Pair<K, number> { constructor(k: K) { super(k, k.length); } }
console.log("constrained:" + new Tagged("abc").entry().join("="));
class Impl extends A implements Sized, Named { name = "b"; size() { return 2; } }
class Private implements Sized { #n = 3; size() { return this.#n; } }
const Expr = class extends A implements Named { name = "e"; };
console.log("implements:" + new Impl().size() + new Impl().name + new Private().size() + new Expr().name);
const ChildAlias = Child, PrivateAlias = Pair;
console.log("generic-alias:" + new ChildAlias<number, string>(7, "a").both() + new PrivateAlias<"k", number>("k", 1).entry().join(""));
function describeThis(this: Impl, suffix: string): string { return this.name + suffix; }
const describeExpression = function (this: Child<number>, n: number): string { return this.both() + n; };
console.log("typed-this:" + describeThis.call(new Impl(), "!") + describeExpression.call(new Child(1, "c"), 2));
function wrap<T>(Inner: new (...a: any[]) => T) { return class extends (Inner as any) { wrapped = true; }; }
const W: any = wrap(Base); console.log("mixin:" + new W(9).show() + new W(9).wrapped);
${chain}
const deep = new L${depth-1}<string>("deep");
console.log("stress:" + deep.level() + ":" + deep.item + ":" + (deep instanceof L0));
`;

test('generic and implementing classes evaluate as their erased ECMAScript definitions',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-generic-classes-'));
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
