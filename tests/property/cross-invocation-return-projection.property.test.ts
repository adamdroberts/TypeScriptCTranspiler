import {nodeReferenceSync} from './node-reference';
import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* One invocation's return can reach a later invocation of the same function
 * through a binding (`previous = run(false)` read inside `run(true)`). Each
 * call's return projection keeps the earlier call's projected value as that
 * completed invocation's result: the later call's own phases (its writes
 * after the read) do not filter it. Every generated program's eval site must
 * propose the source the program actually evaluates (Node computes it). */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function proposed(source:string):readonly string[]|null {
 const found=sourceEvaluationInvocations(program(source),{host:'test262',roots:['source.js']}).find(call=>call.node.getText().startsWith('eval('));
 if(!found)throw new Error('eval site not discovered');
 return found.choices;
}
function actual(source:string):string {
 const node=nodeReferenceSync(['node','-e',`globalThis.print=()=>{};const eval=s=>{process.stdout.write(String(s));};${source}`],{stdout:'pipe',stderr:'pipe',timeout:60000});
 expect({code:node.exitCode,stderr:node.stderr.toString()}).toEqual({code:0,stderr:''});
 return node.stdout.toString();
}

// Where the local starts, whether the guarded branch writes it, and whether a
// write follows the guarded return.
const initials=['let code=previous;','let code;'];
const guardedWrites=['','code=previous;'];
const laterWrites=['code="19;";','code="19;";code=code;',''];
// How the earlier call's result reaches the binding the later call reads.
const transfers=['previous=run(false);','previous=run(false)+"";','var t=run(false);previous=t;','function other(){return run(false);}previous=other();'];
const initialValues=['"7;"','undefined'];

test('a later invocation reads an earlier invocation\'s return through a binding',()=>{
 for(const initial of initials)for(const guarded of guardedWrites)for(const later of laterWrites)for(const transfer of transfers)for(const start of initialValues){
  const fallback=later?'return code;':'return "19;";';
  const source=`let previous=${start};function run(flag){${initial}if(flag){${guarded}return code;}${later}${fallback}}${transfer}print(eval(run(true)));`;
  const expected=actual(source),choices=proposed(source);
  if(expected==='undefined')continue;
  expect({source,proposed:choices===null||choices.includes(expected)}).toEqual({source,proposed:true});
 }
},600_000);

test('a chain of sixty-four calls, each reading the previous call\'s return',()=>{
 let source='let previous="s0;";function run(flag,text){let code=previous;if(flag){return code;}code=text;return code;}';
 for(let index=1;index<=64;index++)source+=index%2?`previous=run(false,"s${index};");`:'previous=run(true);';
 source+='print(eval(run(true)));';
 const expected=actual(source),choices=proposed(source);
 expect({expected,proposed:choices===null||choices.includes(expected)}).toEqual({expected,proposed:true});
},600_000);
