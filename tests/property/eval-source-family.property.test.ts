import {expect,test} from 'bun:test';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {buildProgram} from '../../src/program';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {compile} from '../../src/compile';
import {nodeReferenceSync} from './node-reference';

/* An eval source built from fixed text and String.fromCharCode of an
 * unknown number is one source family: every string it can be is the fixed
 * text with one UTF-16 code unit (ToUint16 of the argument) in the hole.
 * PerformEval parses each member on its own, so where the code unit lands
 * (inside a comment, ending a line comment, inside a RegularExpressionLiteral
 * body or escape, in the name a var declaration declares, or breaking the
 * parse) decides its evaluation. The
 * compiler partitions the 65,536 code units by how the instantiated source
 * parses and compiles each class once; a class whose hole sits in a regular
 * expression body or a declared var's name builds that pattern or name from
 * the actual code unit at run time.
 * Generated programs evaluate each shape over code-unit ranges, directly and
 * indirectly, with the hole reached through variables and templates, and
 * fold every outcome (a RegExp's source, flags and match of the code unit,
 * a completion value, the caught error's constructor, a global the source
 * assigns, a global property so direct and indirect eval share it) into a
 * checksum compared with Node. One program covers the whole
 * code-unit domain for every shape (the stress input). */

function rng(seed:number):()=>number{
 let state=seed>>>0;
 return()=>{state=(state+0x6d2b79f5)>>>0;let t=state;t=Math.imul(t^(t>>>15),t|1);t^=t+Math.imul(t^(t>>>7),t|61);return((t^(t>>>14))>>>0)/4294967296;};
}
/** Fixed text around the hole, as JavaScript string-literal sources. */
const shapes:readonly (readonly [string,string])[]=[
 ['"/"','"/"'],
 ['"var g = 0; /a"','"/g"'],
 ['"/a"','"/g"'],
 ['"/\\\\"','"/"'],
 ['"/nn"','"x/i"'],
 ['"//var "','"y = -1"'],
 ['"/*var "','"x = 1*/ 2"'],
 ['"// "','"\\n 3"'],
 ['"[/"','"/][0]"'],
 ['"var _"','""'],
 ['"var a, _"','", b"'],
];
type Hole='direct'|'template'|'hex'|'variable';
const holes:readonly Hole[]=['direct','template','hex','variable'];
function site(shape:readonly [string,string],hole:Hole,indirect:boolean,low:number,high:number,index:number):string{
 const [prefix,suffix]=shape;
 const unit=hole==='hex'?'String.fromCharCode("0x" + cu.toString(16))':'String.fromCharCode(cu)';
 const source=hole==='template'?`\`\${${prefix}}\${${unit}}\${${suffix}}\``:hole==='variable'?`${prefix} + c${index} + ${suffix}`:`${prefix} + ${unit} + ${suffix}`;
 const call=indirect?`(0, eval)(${source})`:`eval(${source})`;
 return `{
  let hash = 0, counts = {};
  for (let cu = ${low}; cu <= ${high}; cu++) {
    ${hole==='variable'?`var c${index} = ${unit};`:''}
    globalThis.y = 0; globalThis.x = 0; var outcome;
    try {
      const value = ${call};
      outcome = value instanceof RegExp ? "r" + value.source + "/" + value.flags + value.test(String.fromCharCode(cu)) : typeof value + String(value);
    } catch (e) { outcome = "e" + e.constructor.name; }
    const declared = "_" + String.fromCharCode(cu);
    outcome += "|" + globalThis.y + "|" + globalThis.x + "|" + Object.prototype.hasOwnProperty.call(globalThis, declared);
    counts[outcome[0]] = (counts[outcome[0]] || 0) + 1;
    for (let i = 0; i < outcome.length; i++) hash = (Math.imul(hash, 31) + outcome.charCodeAt(i)) >>> 0;
  }
  out.push(${index} + ":" + hash + ":" + JSON.stringify(counts));
}
`;
}
function program(random:()=>number,count:number,full:boolean):string{
 let text='var out = [];\n';
 for(let index=0;index<count;index++){
  const shape=full?shapes[index%shapes.length]!:shapes[Math.floor(random()*shapes.length)]!;
  const hole=full?holes[Math.floor(index/shapes.length)%holes.length]!:holes[Math.floor(random()*holes.length)]!;
  const low=full?0:Math.floor(random()*0x10000),high=full?0xffff:Math.min(0xffff,low+Math.floor(random()*4096));
  text+=site(shape,hole,random()<0.3,low,high,index);
 }
 return text+'console.log(out.join("\\n"));\n';
}
async function compare(name:string,source:string):Promise<void>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-eval-family-'));
 try{
  const entry=join(root,'main.cjs');await writeFile(entry,source);
  const node=nodeReferenceSync(['node',entry],{stdout:'pipe',stderr:'pipe',timeout:300000});
  expect({name,code:node.exitCode,stderr:node.stderr.toString()}).toEqual({name,code:0,stderr:''});
  const diagnostics:string[]=[],output=join(root,'program');
  const built=await compile({entry,output,buildDir:join(root,'build'),diagnosticWriter:x=>diagnostics.push(x)});
  expect({name,code:built.exitCode,diagnostics}).toEqual({name,code:0,diagnostics:[]});
  const native=Bun.spawnSync([output],{stdout:'pipe',stderr:'pipe',timeout:300000});
  expect({name,code:native.exitCode,stderr:native.stderr.toString(),stdout:native.stdout.toString()}).toEqual({name,code:0,stderr:'',stdout:node.stdout.toString()});
 }finally{await rm(root,{recursive:true,force:true});}
}
async function verdict(source:string,whole:boolean):Promise<void>{
 const root=await mkdtemp(join(tmpdir(),'tsc2c-eval-family-verdict-'));
 try{
  const entry=join(root,'main.js');await writeFile(entry,source);
  const built=buildProgram({entry,packageRoot:process.cwd(),retainModuleFailures:true,isolatedScriptRoots:[entry],initializationEntries:[entry]});
  const calls=sourceEvaluationInvocations(built.program,{roots:[entry]}).filter(call=>call.operation==='eval');
  expect(calls.length).toBeGreaterThan(0);
  // Every site resolves: a loop short enough to enumerate lists its
  // sources, any other hole site is one family of the fixed text around one
  // code unit; a site over the whole code-unit domain is always a family.
  for(const call of calls)expect({site:call.node.getText(),resolved:call.choices!==null,listed:(call.families?.length??0)>0||(call.choices?.length??0)>0,
   family:whole?(call.families?.length??0)===1:true}).toEqual({site:call.node.getText(),resolved:true,listed:true,family:true});
 }finally{await rm(root,{recursive:true,force:true});}
}

test('eval sources with one code-unit hole are source families that run like Node',async()=>{
 const source=program(rng(0xfa31),12,false);
 await verdict(source,false);
 await compare('families',source);
},1200000);

test('every shape over the whole code-unit domain',async()=>{
 const source=program(rng(0xbeef),shapes.length*holes.length,true);
 await verdict(source,true);
 await compare('stress',source);
},1800000);
