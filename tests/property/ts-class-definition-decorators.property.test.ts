import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* Standard decorators on classes evaluated as class definitions (derived
 * classes, classes with private names, class expressions). Decorators are
 * evaluated in source order and applied from the last to the first, in
 * TypeScript's order: static methods and accessors, instance ones, static
 * fields, instance fields, then the class. A method, getter or setter
 * decorator may replace its function; a field decorator returns an
 * initializer the initial value passes through; an auto-accessor decorator
 * returns get/set/init; a class decorator may replace the class, which the
 * class name then names. addInitializer queues extra initializers: a
 * method's before the first field of the instance (or class), a field's
 * right after it is defined, the class's after its static elements; after
 * decoration completes it throws a TypeError, as does a non-function
 * result. Private elements are decorated through their access object.
 * Partitions: each element kind, static and private elements, field
 * initializer chains, auto-accessors, class replacement, a class whose only
 * element is a method (its extra initializers still run), errors. The
 * compiled program must print what Node prints for the TypeScript
 * transpilation (the log records evaluation, application and initializer
 * order); the stress is 64 decorators on one method. */

const source=`
const log: string[] = [];
class Base { base = "b"; }
function wrap(tag: string) {
  log.push("eval:" + tag);
  return function (value: any, context: ClassMethodDecoratorContext | ClassGetterDecoratorContext | ClassSetterDecoratorContext): any {
    log.push("apply:" + tag + ":" + context.kind + ":" + String(context.name) + ":" + context.static + ":" + context.private);
    if (context.kind === "setter") return function (this: any, v: any) { value.call(this, v + "!" + tag); };
    return function (this: any, ...args: any[]) { return tag + "(" + value.apply(this, args) + ")"; };
  };
}
function track(value: any, context: ClassMethodDecoratorContext) {
  context.addInitializer(function (this: any) { log.push("init:" + String(context.name) + ":" + (typeof this === "function" ? "class" : "instance")); });
}
function times(n: number) { return function (_: undefined, context: ClassFieldDecoratorContext) { log.push("field:" + String(context.name)); context.addInitializer(function (this: any) { log.push("field-extra:" + String(context.name)); }); return (initial: number) => initial * n; }; }
class Methods extends Base {
  stored = "s";
  @wrap("outer") @wrap("inner") greet(name: string) { return "hi " + name; }
  @wrap("g") get value() { return this.stored; }
  @wrap("s") set value(v: string) { this.stored = v; }
  @wrap("st") static make() { return "made"; }
  @track ping() { return "pong"; }
  @track static sping() { return "spong"; }
  @times(2) @times(3) count = 5;
  @times(10) static total = 1;
  plain = (log.push("plain-field"), 1);
}
const m = new Methods();
m.value = "x";
console.log("methods:" + m.greet("a") + "|" + m.value + "|" + Methods.make() + "|" + m.ping() + Methods.sping());
console.log("fields:" + m.count + "|" + Methods.total + "|" + m.base);
function capture(_: any, context: ClassMethodDecoratorContext | ClassFieldDecoratorContext | ClassGetterDecoratorContext) {
  (capture as any).access = context.access;
  log.push("private:" + context.kind + ":" + String(context.name) + ":" + context.private);
}
class Privates extends Base {
  @capture #secret = 41;
  static check(o: Privates) { return (o as any).#secret; }
  @wrap("pm") #hidden() { return "hidden"; }
  callHidden() { return this.#hidden(); }
}
const p = new Privates();
const access = (capture as any).access;
console.log("private:" + access.has(p) + access.has({}) + access.get(p) + p.callHidden());
access.set(p, 42);
console.log("private-set:" + Privates.check(p));
function logged(target: ClassAccessorDecoratorTarget<any, number>, context: ClassAccessorDecoratorContext) {
  return { get(this: any) { log.push("get:" + String(context.name)); return target.get.call(this) * 100; }, set(this: any, v: number) { target.set.call(this, v + 1); }, init(v: number) { return v + 1000; } };
}
class Accessors extends Base { @logged accessor a = 1; @logged static accessor s = 2; @logged accessor #p = 3; readP() { return this.#p; } }
const acc = new Accessors(); acc.a = 5;
console.log("accessors:" + acc.a + "|" + Accessors.s + "|" + acc.readP() + "|" + Object.keys(acc).join(","));
function replace<T extends new (...a: any[]) => object>(target: T, context: ClassDecoratorContext) {
  log.push("class:" + String(context.name));
  context.addInitializer(function (this: any) { log.push("class-extra:" + this.label); });
  return class extends target { replaced = true; };
}
@replace class Replaced extends Base { static label = "L"; static self() { return Replaced; } }
const r = new Replaced() as any;
console.log("class:" + r.replaced + r.base + (Replaced.self() === Replaced) + (r instanceof Replaced));
const Expr = @replace class extends Base { static label = "E"; };
console.log("class-expression:" + (new Expr() as any).replaced);
let failure = "none";
try { class Bad extends Base { @((() => 5) as any) m() {} } } catch (e) { failure = (e as Error).constructor.name; }
let late = "none";
let saved: ((f: () => void) => void) | undefined;
class Late extends Base { @((_: any, c: ClassMethodDecoratorContext) => { saved = c.addInitializer; }) m() {} }
try { saved!(() => {}); } catch (e) { late = (e as Error).constructor.name; }
console.log("errors:" + failure + late);
function initClass(_: any, context: ClassDecoratorContext) { context.addInitializer(() => { log.push("fieldless-class:" + String(context.name)); }); }
function initMethod(_: any, context: ClassMethodDecoratorContext) { context.addInitializer(() => { log.push("fieldless-method:" + String(context.name)); }); }
@initClass class Fieldless extends Base { @initMethod method() {} }
new Fieldless();
const many: any[] = Array.from({ length: 64 }, (_, i) => (value: any) => function (this: any) { return value.call(this) + i; });
class Stress extends Base { @(many[0]) @(many[1]) @(many[2]) @(many[3]) @(many[4]) @(many[5]) @(many[6]) @(many[7]) @(many[8]) @(many[9]) @(many[10]) @(many[11]) @(many[12]) @(many[13]) @(many[14]) @(many[15]) @(many[16]) @(many[17]) @(many[18]) @(many[19]) @(many[20]) @(many[21]) @(many[22]) @(many[23]) @(many[24]) @(many[25]) @(many[26]) @(many[27]) @(many[28]) @(many[29]) @(many[30]) @(many[31]) @(many[32]) @(many[33]) @(many[34]) @(many[35]) @(many[36]) @(many[37]) @(many[38]) @(many[39]) @(many[40]) @(many[41]) @(many[42]) @(many[43]) @(many[44]) @(many[45]) @(many[46]) @(many[47]) @(many[48]) @(many[49]) @(many[50]) @(many[51]) @(many[52]) @(many[53]) @(many[54]) @(many[55]) @(many[56]) @(many[57]) @(many[58]) @(many[59]) @(many[60]) @(many[61]) @(many[62]) @(many[63]) sum() { return 0; } }
console.log("stress:" + new Stress().sum());
console.log("log:" + log.join(","));
`;

test('decorators decorate class definitions in TypeScript order',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-decorators-'));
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
