import {expect,test} from 'bun:test';
import ts from 'typescript';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* TypeScript parameter properties of classes evaluated as class
 * definitions. Each one is a field of the class declared ahead of the
 * class's own fields (TypeScript's `p;`), so it is defined as undefined with
 * the other fields, then assigned the parameter's value (`this.p = p`): in a
 * base class at the start of the constructor body, in a derived class right
 * after the super() call. The base's fields come first in own-key order, a
 * field initializer reading it sees undefined, an inherited setter of the
 * same name is shadowed, the constructor body reads it, and a further
 * derived class adds its own after its base's. TypeScript assigns after a
 * derived class's super() only for a super() statement of the constructor
 * body. Partitions: modifiers (private, public readonly, protected), a plain
 * parameter beside them, a default value, public, private and static fields
 * beside them, a parameter reassigned before super(), a three-level chain, a
 * later statement after super(), a base class with private names, a local
 * class and a class expression. The
 * compiled program must print what Node prints for the TypeScript
 * transpilation; the stress is 64 parameter properties. */

const many=Array.from({length:64},(_,index)=>`public p${index}: number`).join(', ');
const source=`
class Base { tag = "base"; describe(): string { return "b"; } }
class Sq extends Base { constructor(private s: number, public readonly label: string, extra: number) { super(); console.log("in:" + this.s + extra); } area() { return this.s * this.s; } }
const q = new Sq(3, "sq", 7);
console.log("modifiers:" + q.area() + ":" + q.label + ":" + Object.keys(q).join(","));
class Setter { set s(v: number) { console.log("setter-ran"); } }
// @ts-ignore: TS2610 (a field over an inherited accessor) and TS2729 (b reads s before its assignment) are the observed behaviour
class Fields extends Setter { a = 1; #p = 2; static z = 3; constructor(public s: number, private t = 4) { super(); } b = this.s; read() { return this.#p + this.t; } }
const f = new Fields(5);
console.log("fields:" + Object.keys(f).join(",") + ":" + f.s + ":" + f.b + ":" + f.read() + ":" + Fields.z);
// @ts-ignore: TS2729 (b reads n before its assignment) is the observed behaviour
class Own { #secret = 1; a = 1; b = this.n; constructor(public n: number, protected readonly m = n * 2) { console.log("own-body:" + this.n + this.m); } sum() { return this.#secret + this.n + this.m; } }
const own = new Own(3);
console.log("own:" + Object.keys(own).join(",") + ":" + own.b + ":" + own.sum());
function local(x: string) { class Local { constructor(public x: string, public y = x + "!") {} } return new Local(x); }
console.log("local:" + JSON.stringify(local("hi")));
const Expression = class { #h = 0; constructor(public value = 1, private label = "c") {} describe() { return this.label + this.value + this.#h; } };
console.log("expression:" + new Expression().value + new Expression(5).describe() + Object.keys(new Expression()).join(","));
class OwnChild extends Own { constructor(public extra: string) { super(7); } }
console.log("own-child:" + Object.keys(new OwnChild("e")).join(","));
class Early extends Base { constructor(public n: number) { n = n + 1; super(); } }
console.log("reassigned:" + new Early(1).n);
class Deep extends Sq { constructor(protected d: string) { super(2, "deep", 0); } }
const d = new Deep("x");
console.log("chain:" + Object.keys(d).join(",") + ":" + d.area() + ":" + d.describe());
class After extends Base { constructor(public e: number) { super(); this.e = this.e * 2; super.describe(); } }
console.log("after:" + new After(9).e);
class Many extends Base { constructor(${many}) { super(); } }
const m = new Many(${Array.from({length:64},(_,index)=>index).join(', ')});
console.log("stress:" + Object.keys(m).length + ":" + (m.p0 + m.p63));
`;

test('derived class parameter properties are defined when super() returns',async()=>{
 const temporary=await fs.mkdtemp(path.join(os.tmpdir(),'tsc2c-ts-parameter-properties-'));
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
