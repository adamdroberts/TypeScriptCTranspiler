import {nodeReferenceSync} from './node-reference';
import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A logical expression (`a || b`, `a && b`, `a ?? b`) whose left operand is
 * a text operation selects that operation's values. When the selected value
 * reaches the operation again (a field written with `m || ""` and read back by
 * a toString that `"y" + e` calls), listing the values one by one makes a new,
 * longer String on every pass, and the analysis never closes (Test262
 * built-ins/AsyncGeneratorPrototype/throw/return-rejected-promise.js through
 * the harness' Test262Error). Every generated program must finish its analysis,
 * and its eval site must propose the source the program evaluates, or none. */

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

const operators=['||','&&','??'];
const fallbacks=['""','"z"'];
// The text that reaches the selection again: every value selected by ||
// and ??, or one that also has a falsy value || drops.
const lefts=['"y"+e','""+(c%2?"":"y"+e)','""+(c%2?"y":"y"+e)'];
// Whether the recursion depends on the cycle's guard.
const guards=['!(e.message=m)','c<3'];

test('a logical selection inside a String cycle closes',()=>{
 for(const operator of operators)for(const fallback of fallbacks)for(const left of lefts)for(const guard of guards){
  const source=`function E(m){this.message=m${operator}${fallback}}E.prototype.toString=function(){return "E: "+this.message};`+
   `var m="x",c=0;function h(e){c++;if(${guard})h(new E(${left}));return e}var out=h(new E(m));eval(c>2?"1;":"2;");`;
  const started=performance.now(),choices=proposed(source),seconds=(performance.now()-started)/1000;
  const expected=actual(source);
  expect({source,closed:seconds<60,proposed:choices===null||choices.includes(expected)}).toEqual({source,closed:true,proposed:true});
 }
},600_000);

test('sixty-four constructors in one String cycle, each selecting with ||',()=>{
 let source='var m="x",c=0;';
 for(let index=0;index<64;index++)source+=`function E${index}(m){this.message=m||""}E${index}.prototype.toString=function(){return "E: "+this.message};`;
 source+='function h(e){c++;if(c<3){';
 for(let index=0;index<64;index++)source+=`h(new E${index}(""+(c%2?"":"y"+e)));`;
 source+='}return e}h(new E0(m));eval(c>2?"1;":"2;");';
 const started=performance.now(),choices=proposed(source),seconds=(performance.now()-started)/1000;
 const expected=actual(source);
 expect({closed:seconds<300,proposed:choices===null||choices.includes(expected)}).toEqual({closed:true,proposed:true});
},600_000);
