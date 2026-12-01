import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A builtin's instance defines, sets and deletes properties by algorithms
 * ECMA-262 fixes (ES2026 10.1, 10.4): only an Array's "length"
 * (ArraySetLength's ToNumber) and a TypedArray's canonical numeric keys
 * (ToNumber of the value) convert the written value, and no [[Delete]] runs
 * user code. Each instance is handed back by a native, as a native value
 * that may be any object a native held (Array.prototype.concat) or as the
 * represented instance itself (findLast), and a keyed definition, Set or
 * deletion through it writes a value whose valueOf records that it ran. The same program runs here as the oracle: its output must be one of
 * the eval's finite choices. A write that cannot convert runs no unknown
 * code, so it must not lose the eval (null); one that converts may take the
 * opaque conversion path. The stored value itself escapes (a native may
 * read it back and convert it), so 'converted' may stay a choice where the
 * oracle does not convert. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-builtin-algorithms-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}

const instances=["new Error('e')","new Date(0)","new Map()","new String('ab')","new Array(2)","new Uint8Array(4)"] as const;
const writes=[
 (key:string)=>`Reflect.defineProperty(alias, ${key}, { value: hostile, writable: true, enumerable: true, configurable: true });`,
 (key:string)=>`Reflect.set(alias, ${key}, hostile);`,
 (key:string)=>`Reflect.deleteProperty(alias, ${key});`,
] as const;
const aliases=['[instance].concat()[0]','[instance].findLast(function () { return true; })'] as const;
const keys=["'k'","Symbol.iterator","'length'","'1'"] as const;

test('writes through native values convert only where a builtin instance algorithm does',async()=>{
 for(const alias of aliases)for(const instance of instances)for(const write of writes)for(const key of keys){
  const body=`var w = '1';
function setW(value) { w = value; }
var instance = ${instance};
var alias = ${alias};
var hostile = { valueOf: function () { setW('converted'); return 1; } };
${write(key)}
eval("print('" + w + "')");
`;
  const printed:string[]=[];
  new Function('print',body)((text:string)=>printed.push(text));
  const result=await choices(body);
  const label={alias,instance,write:write(key)};
  const observed=`print('${printed[0]}')`,converted=printed[0]==="converted";
  expect({...label,admitted:result===null?converted:result.includes(observed)&&result.every(choice=>choice==="print('1')"||choice==="print('converted')")}).toEqual({...label,admitted:true});
 }
},900_000);
