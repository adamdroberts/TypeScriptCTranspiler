import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A native value (another Realm's intrinsic, a value a native returned)
 * may be any object that has reached a native, but only from the point it
 * reached one: a native's mutation of such a value cannot change an object
 * that escapes to a native only later in the Script. Each mutating native of
 * another Realm's Array.prototype runs before or after the program's
 * object reaches Array.prototype.concat; the program then reads the
 * object's own data property back for eval. The same program runs with a
 * node:vm context per Realm as the oracle: its output must be a choice,
 * and where the mutation precedes the escape the choice is exactly it. */

async function choices(source:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-escape-order-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,source);
  return sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],host:'test262'})[0]?.choices??null;
 }finally{await rm(directory,{recursive:true,force:true});}
}

function oracle(body:string):string{
 const printed:string[]=[];
 const main=vm.createContext({print:(text:string)=>printed.push(String(text))});
 main.$262={createRealm:()=>{const context=vm.createContext({});return {global:vm.runInContext('globalThis',context)};}};
 vm.runInContext(body,main);
 return `print('${printed[0]}')`;
}

const mutations=['foreign.reverse();','foreign.copyWithin(0, 0);','foreign.fill(0, 0, 0);','foreign.sort();'] as const;

test('a native mutation reaches only objects that escaped before it',async()=>{
 for(const mutation of mutations)for(const order of ['before','after'] as const){
  const escape='var copy = [holder].concat();';
  const body=`var w = '1';
var foreign = $262.createRealm().global.Array.prototype;
var holder = { x: 'a' };
${order==='before'?mutation+'\n'+escape:escape+'\n'+mutation}
w = holder.x;
eval("print('" + w + "')");
`;
  const expected=oracle(body),result=await choices(body);
  if(order==='before')expect({mutation,order,result}).toEqual({mutation,order,result:[expected]});
  else expect({mutation,order,admitted:result===null||result.includes(expected)}).toEqual({mutation,order,admitted:true});
 }
},600_000);
