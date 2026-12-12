import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Object.setPrototypeOf / Reflect.setPrototypeOf on a native value (here an
 * intrinsic of a $262.createRealm() Realm) calls its [[SetPrototypeOf]]:
 * OrdinarySetPrototypeOf, or the trap of a Proxy that already escaped to
 * natives, whose calls that escape models. Neither runs unknown code, so a
 * later read of a program binding in a repeated context keeps its values.
 * The new prototype still escapes to natives, and a trap a program Proxy
 * brought to natives may still run: an eval reading a binding such a trap
 * writes stays sound (it proposes the written source or stays unknown). */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}

const calls=['Object.setPrototypeOf','Reflect.setPrototypeOf'];
const targets=['other[name].prototype','other.Object.prototype','other.Array.prototype','Object.getPrototypeOf(other[name].prototype)'];
const prototypes=['{}','null','new Proxy({},{})','new Proxy(Object.getPrototypeOf(other[name].prototype),{set(t,k,v,r){seen+=String(k);return true;}})'];
const loops=[
 (body:string)=>`for(const name of ["Number","String"]){${body}}`,
 (body:string)=>`for(let i=0;i<2;i++){const name="Boolean";${body}}`,
];

test('a native target\'s prototype write runs no unknown code',()=>{
 for(const call of calls)for(const target of targets)for(const prototype of prototypes)for(const loop of loops){
  const source=`var src="1;",seen="";const other=$262.createRealm().global;${loop(`eval(src);${call}(${target},${prototype});`)}`;
  expect({source,choices:proposed(source)}).toEqual({source,choices:[['1;']]});
 }
});

test('a trap a program Proxy brought to natives stays observable',()=>{
 for(const call of calls)for(const loop of loops){
  const source=`var src="1;";const other=$262.createRealm().global;other.box=new Proxy({},{setPrototypeOf(t,p){src="2;";return Reflect.setPrototypeOf(t,p);}});const boxed=other.box;${loop(`eval(src);${call}(boxed,{});`)}`;
  for(const choices of proposed(source))expect({source,sound:choices===null||choices.includes('1;')&&choices.includes('2;')}).toEqual({source,sound:true});
 }
});

test('sixty-four native prototype writes in one loop',()=>{
 let body='eval(src);';
 for(let index=0;index<64;index++)body+=`Object.setPrototypeOf(other[names[${index%8}]].prototype,new Proxy({},{}));`;
 const source=`var src="1;";const other=$262.createRealm().global;const names=["Number","String","Boolean","Object","Array","Function","Error","Date"];for(let i=0;i<2;i++){${body}}`;
 expect(proposed(source)).toEqual([['1;']]);
});
