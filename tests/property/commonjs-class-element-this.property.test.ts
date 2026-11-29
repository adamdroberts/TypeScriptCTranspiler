import {expect,test} from 'bun:test';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* `this` in a CommonJS module's class elements. The module body runs in the
 * loader's wrapper, so its own `this` is module.exports; a class field
 * initializer and a static block are each evaluated as a method of the
 * class, with the instance (a field) or the class (a static field or block)
 * as `this`, and an arrow inside one inherits that `this`. A computed key is
 * evaluated in the module body. Partitions: instance and static fields,
 * arrows in each, a static block assigning a nested class, a computed key,
 * a method and the module body. The compiled program must print what Node
 * prints; the stress is a chain of 64 classes each created by the previous
 * one's static block. */

const depth=64;
const chain=Array.from({length:depth},(_,index)=>`class C${index} { static level = ${index}; static { this.Next = ${index+1<depth?`C${index+1}`:'null'}; this.self = this; } }`).reverse().join('\n');
const source=`
class A { x = this; y = () => this; [this === module.exports ? "outerKey" : "other"] = 1; static s = this; static t = () => this; method() { return this; } }
const a = new A();
console.log("fields:" + (a.x === a) + (a.y() === a) + ("outerKey" in a) + (A.s === A) + (A.t() === A) + (a.method() === a));
class Outer { static { this.Inner = class { read() { return "inner"; } }; } }
console.log("static-block:" + new Outer.Inner().read());
console.log("module:" + (this === module.exports) + (typeof exports));
${chain}
let level = C0, count = 0; while (level) { if (level.self !== level) throw new Error("self"); count += level.level; level = level.Next; }
console.log("stress:" + count);
`;

test('class elements of a CommonJS module have their own this',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-commonjs-element-this-'));
 try{
  const entry=path.join(temporary,'main.cjs'),output=path.join(temporary,'program'),diagnostics:string[]=[];
  await fs.writeFile(entry,source);
  const reference=nodeReferenceSync(['node',entry],{stdout:'pipe',stderr:'pipe',timeout:30_000});
  expect({exitCode:reference.exitCode,stderr:reference.stderr.toString()}).toEqual({exitCode:0,stderr:''});
  const result=await compile({entry,output,buildDir:path.join(temporary,'build'),diagnosticWriter:message=>diagnostics.push(message)});
  expect({exitCode:result.exitCode,diagnostics:diagnostics.join('')}).toEqual({exitCode:0,diagnostics:''});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:30_000});
  expect({exitCode:native.exitCode,stderr:native.stderr.toString()}).toEqual({exitCode:0,stderr:''});
  expect(native.stdout.toString()).toBe(reference.stdout.toString());
 }finally{await fs.rm(temporary,{recursive:true,force:true});}
},600_000);
