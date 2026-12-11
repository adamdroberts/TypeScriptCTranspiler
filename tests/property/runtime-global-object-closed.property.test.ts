import {expect,test} from 'bun:test';
import ts from 'typescript';
import {mkdtemp,rm,writeFile} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations,type SourceValueGraphEntries} from '../../src/source-value-flow';

/* The compiled runtime is the host of the program it runs: its global object
 * holds exactly the runtime's global bindings and the properties the program
 * defines on it (InitializeHostDefinedRealm, ES2026 9.6). A read of the global
 * object under any other name finds no property, so calling it throws a
 * TypeError and runs no code. Without a host the same property may be one the
 * host provides (an external input of unknown behaviour). Each program's final
 * eval selects a source by what a read observed; the discovery loop must reach
 * exactly the sources evaluation can select. */

async function discovered(program:string,host:SourceValueGraphEntries['host']):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-runtime-global-object-'));
 try{
  const entry=join(directory,'main.js');await writeFile(entry,program);
  const invocations=sourceEvaluationInvocations(ts.createProgram([entry],{allowJs:true,noLib:true}),{roots:[entry],...(host?{host}:{})});
  const last=invocations.find(invocation=>invocation.node.getSourceFile().fileName===entry&&invocation.node.getText().startsWith('eval(mainValue'));
  if(!last)throw new Error('final eval not discovered');
  return last.choices===null?null:[...last.choices].sort();
 }finally{await rm(directory,{recursive:true,force:true});}
}

// References to the global object, and ways to read an unbound name of it.
const receivers=['globalThis','this','(0, eval)("this")'];
const reads=[(base:string)=>`${base}.method(marker)`,(base:string)=>`${base}["method"](marker)`,(base:string)=>`var held = ${base}.method; held(marker)`];
const prelude='var mainValue = "main";\nvar marker = {token: 83};\n';
const final='eval(mainValue === "main" ? "T;" : "F;");\n';

test('an unbound property of the runtime\'s global object runs no code',async()=>{
 for(const receiver of receivers)for(const read of reads){
  const program=`${prelude}try { ${read(receiver)}; } catch (error) {}\n${final}`;
  expect({program,sources:await discovered(program,'runtime')}).toEqual({program,sources:['T;']});
  // Without a host the property is an external input, which may be code
  // that writes the global `mainValue`.
  if(receiver!=='(0, eval)("this")')expect({program,open:await discovered(program,undefined)}).not.toEqual({program,open:['T;']});
 }
},900_000);

test('a property the program defines on the global object still runs',async()=>{
 for(const definition of ['globalThis.method = function () { mainValue = "changed"; };','Object.defineProperty(globalThis, "method", {value: function () { mainValue = "changed"; }, configurable: true});','function method() { mainValue = "changed"; }']){
  const program=`${prelude}${definition}\ntry { globalThis.method(marker); } catch (error) {}\n${final}`;
  expect({definition,sources:await discovered(program,'runtime')}).toEqual({definition,sources:['F;','T;']});
 }
},900_000);

test('two hundred unbound names of the runtime\'s global object stay exact',async()=>{
 let program=prelude;
 for(let index=0;index<200;index++)program+=`try { globalThis.member${index}(marker); } catch (error) {}\n`;
 program+=final;
 expect(await discovered(program,'runtime')).toEqual(['T;']);
},900_000);
