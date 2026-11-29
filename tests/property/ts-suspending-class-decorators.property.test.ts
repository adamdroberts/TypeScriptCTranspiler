import {expect,test} from 'bun:test';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';

/* Decorators on class definitions that suspend: a computed key or heritage
 * containing await, a computed key containing yield. The decorator lists are
 * evaluated in source order with the definition (the class's before it
 * starts, an element's before its key) and applied when the definition
 * completes, as for any class definition. TypeScript's own ES2022 emit
 * cannot run these (it moves an awaited key into a non-async arrow), so the
 * expected output is stated: replaced methods, a field initializer, class
 * replacement, and the decoration order (methods, fields, then the class). */

const source=`
const log: string[] = [];
function tag(label: string) { return function (value: any, context: DecoratorContext): any { log.push(label + ":" + context.kind + ":" + String(context.name)); if (context.kind === "method") return function (this: any, ...a: any[]) { return label + "(" + value.apply(this, a) + ")"; }; if (context.kind === "field") return (v: number) => v * 10; if (context.kind === "class") return class extends (value as any) { replaced = true; }; }; }
class Base { base = "b"; }
async function make(): Promise<string> {
  // @ts-ignore: TS1166 (an awaited computed field name)
  @tag("cls") class Keyed { @tag("m") [await Promise.resolve("method" as const)]() { return "body"; } @tag("f") [await Promise.resolve("field" as const)] = 2; plain = 1; }
  const k = new Keyed() as any;
  @tag("derived") class Derived extends (await Promise.resolve(Base)) { @tag("dm") greet() { return "hi" + this.base; } }
  const d = new Derived() as any;
  return k.method() + k.field + k.replaced + d.greet() + d.replaced;
}
function* gen(): Generator<string, string, string> {
  class G { @tag("gm") [(yield "key") as "named"]() { return "g"; } }
  return (new G() as any).named();
}
const it = gen(); it.next();
const genResult = it.next("named").value;
make().then(result => { console.log("async:" + result); console.log("generator:" + genResult); console.log("log:" + log.join(",")); });
`;
const expected=[
 'async:m(body)20truedm(hib)true',
 'generator:gm(g)',
 'log:gm:method:named,m:method:method,f:field:field,cls:class:Keyed,dm:method:greet,derived:class:Derived',
 ''].join('\n');

test('decorated class definitions that suspend are decorated when they complete',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-suspending-decorators-'));
 try{
  const entry=path.join(temporary,'main.ts'),output=path.join(temporary,'program'),diagnostics:string[]=[];
  await fs.writeFile(entry,source);
  const result=await compile({entry,output,buildDir:path.join(temporary,'build'),diagnosticWriter:message=>diagnostics.push(message)});
  expect({exitCode:result.exitCode,diagnostics:diagnostics.join('')}).toEqual({exitCode:0,diagnostics:''});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:30_000});
  expect({exitCode:native.exitCode,stderr:native.stderr.toString(),stdout:native.stdout.toString()}).toEqual({exitCode:0,stderr:'',stdout:expected});
 }finally{await fs.rm(temporary,{recursive:true,force:true});}
},600_000);
