import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Each program ends with eval("print('" + w + "')"), so the eval's finite
 * choices are exactly the values the analysis lets reach the global `w`;
 * null means the analysis lost `w` (an unknown value or unknown code).
 *
 * Keyed writes through a foreign value: another Realm's Array.prototype is
 * a value the analysis does not represent, so it may be any Realm's global
 * object or any object that reached a native. Every write form (Set,
 * DefineOwnProperty, Delete; through Reflect or syntax) with a known key
 * changes only that key: `w` stays exact unless the key is "w", where a Set
 * or definition adds exactly the stored value.
 *
 * Native aliases stay sound: an object handed back by a native that is
 * deleted through that native value loses exactly the deleted key, so a
 * getter on its prototype runs only when the key is the shadowing one; a
 * data definition through it may change that key's value and enumerability
 * (the program's own run is the oracle) without escaping the whole object.
 *
 * Creation order: a mutation through a native value cannot reach an object
 * created after it.
 *
 * for-in keys are Strings (ES2026 14.7.5.9): an array pattern in the head
 * iterates them with %String.prototype%[@@iterator] and runs no unknown
 * code, for any number and kind of keys. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-foreign-keyed-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}

const prelude="var w = '1';\nfunction setW(value) { w = value; }\n";
const finish="\neval(\"print('\" + w + \"')\");\n";
const writes=[
 (key:string)=>`Reflect.deleteProperty(foreign, ${key});`,
 (key:string)=>`Reflect.set(foreign, ${key}, 2);`,
 (key:string)=>`Reflect.defineProperty(foreign, ${key}, { value: 2, writable: true, enumerable: true, configurable: true });`,
 (key:string)=>`delete foreign[${key}];`,
 (key:string)=>`foreign[${key}] = 2;`,
] as const;

test('known-key writes through a foreign value change only that key',async()=>{
 for(const write of writes)for(const key of ["'w'","'other'","Symbol.iterator"]){
  const statement=write(key);
  const result=await choices(prelude+"var foreign = $262.createRealm().global.Array.prototype;\n"+statement+finish);
  // A Set or data definition of "w" through a value that may be a global
  // object stores the program's 2 into that binding (a native value's
  // [[Set]] and [[DefineOwnProperty]] run no unknown code); a deletion of
  // "w" fails closed.
  const expected=key!=="'w'"?["print('1')"]:/delete/i.test(statement)?null:["print('1')","print('2')"];
  expect({statement,result}).toEqual({statement,result:expected});
 }
},600_000);

test('a deletion through a native alias removes exactly its key',async()=>{
 const aliases=["[holder].findLast(function () { return true; })","Array.from([holder])[0]"];
 for(const alias of aliases)for(const key of ['k','other']){
  const source=prelude+`var proto = { get k() { setW('proto'); return 1; } };
var holder = Object.create(proto);
Object.defineProperty(holder, 'k', { value: 2, configurable: true });
var alias = ${alias};
Reflect.deleteProperty(alias, '${key}');
holder.k;`+finish;
  // Oracle: the getter runs exactly when the own property is deleted.
  let ran=false;const proto={get k(){ran=true;return 1;}};const holder=Object.create(proto);Object.defineProperty(holder,'k',{value:2,configurable:true});
  Reflect.deleteProperty(holder,key);void holder.k;
  expect({alias,key,result:await choices(source)}).toEqual({alias,key,result:ran?["print('1')","print('proto')"]:["print('1')"]});
 }
},600_000);

test('a data definition through a native alias reaches exactly its key',async()=>{
 const aliases=["[holder].findLast(function () { return true; })","Array.from([holder])[0]"];
 const definitions=["Reflect.defineProperty","Object.defineProperty"];
 for(const alias of aliases)for(const define of definitions)for(const key of ['k','other']){
  const body=`var holder = Object.defineProperty({}, 'k', { value: 1, writable: true, configurable: true });
var alias = ${alias};
${define}(alias, '${key}', { value: 'defined', writable: true, enumerable: true, configurable: true });
setW(typeof holder.k + ':' + holder.propertyIsEnumerable('k') + ':' + holder.propertyIsEnumerable('other'));`;
  // Oracle: the same program, whose alias is the holder itself.
  let observed='';new Function('setW',body)((value:string)=>{observed=value;});
  const result=await choices(prelude+body+finish);
  expect({alias,define,key,admitted:result!==null&&result.includes(`print('${observed}')`)}).toEqual({alias,define,key,admitted:true});
 }
},600_000);

test('a native-alias mutation does not reach an object created after it',async()=>{
 const source=prelude+`var foreign = $262.createRealm().global.Array.prototype;
Reflect.deleteProperty(foreign, "__proto__");
var descriptor = { value: 1, writable: true, enumerable: true, configurable: true };
[descriptor].findLast(function () { return true; });
Reflect.defineProperty({}, 'y', descriptor);`+finish;
 expect(await choices(source)).toEqual(["print('1')"]);
},300_000);

test('for-in keys are Strings for array patterns in the head',async()=>{
 for(const count of [1,3,17])for(const integer of [false,true]){
  const properties=Array.from({length:count},(_,index)=>`${integer?index:JSON.stringify('k'+index)}: ${index}`).join(', ');
  const source=prelude+`var text = '';
for (var [first, ...rest] in { ${properties} }) text += first + rest.join('');
for (let [only] in { ${properties} }) text += only;`+finish;
  expect({count,integer,result:await choices(source)}).toEqual({count,integer,result:["print('1')"]});
 }
},600_000);
