import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript class members that are types only: a `declare` field, an index
 * signature, an optional method and an overload signature. TypeScript emits
 * nothing for them, so they define no field, own property or prototype
 * member: a `declare` field exists only once assigned, keeps an inherited
 * field's value when it redeclares it, and a `declare static` field is absent
 * from the constructor. Partitions: plain, private-name and derived owners,
 * an assignment in the constructor, a static declaration, and the other
 * type-only members. The compiled program must print what Node prints for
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
