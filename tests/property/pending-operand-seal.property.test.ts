import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* An eval whose source a later solve generates gives its handler a pending
 * completion. An expression whose operand holds nothing but such pending
 * (and abrupt) completions, such as a use of the catch parameter, waits for
 * that solve: it is pending, not unknown code. Sealed as unknown, printing it
 * converted an unknown value, whose opaque effect made the eval's own source
 * unproven. One solve must keep the eval's source the finite set of Strings
 * the observed expressions convert to. */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function choices(source:string):readonly string[]|null {
 const found=sourceEvaluationInvocations(program(source),{host:'test262',roots:['source.js']}).find(call=>call.node.getText()==='eval(source)');
 if(!found)throw new Error('eval(source) not discovered');
 return found.choices===null?null:[...found.choices].sort();
}

// Uses of the catch parameter by operator family.
const uses=['error instanceof TypeError','typeof error','error + ""','error === 1','error.message','!error','error?.name','[error][0]','`${error}`','error < 1','error instanceof TypeError ? "a" : "b"'];
// Observed values, each converted by a different path, and their Strings.
const observed:[string,string][]=[['({valueOf(){return {};},toString(){return "12";}})<"9"',"'true'"],['`value:${({toString(){return "12";}})}`',"'value:12'"],['7*3',"'21'"]];
const prelude='function observe(source){print(String(eval(source)));}\n';
const attempt=(value:string,use:string)=>`try{observe("'"+String(${value})+"'");}catch(error){print(${use});}\n`;

test('a use of a catch parameter only a pending eval completion reaches runs no unknown code',()=>{
 for(const use of uses)for(const [index,[second,text]] of observed.entries())if(index>0){
  const source=prelude+attempt(observed[0]![0],use)+attempt(second,use);
  expect({use,second,choices:choices(source)}).toEqual({use,second,choices:[observed[0]![1],text].sort()});
 }
},900_000);

test('a catch parameter program code reaches still runs its conversion',()=>{
 const source=prelude+attempt(observed[0]![0],'error')+attempt(observed[1]![0],'error')+'try{throw {toString(){ globalThis.observe = function(){}; return "x"; }};}catch(error){print(error);}\n';
 // The thrown object's toString runs; observe keeps its eval.
 expect(choices(source)).toEqual([observed[0]![1],observed[1]![1]].sort());
},900_000);

test('a program with sixty-four pending catch parameters stays exact',()=>{
 let source=prelude;
 for(let index=0;index<64;index++)source+=attempt(observed[index%observed.length]![0],uses[index%uses.length]!);
 expect(choices(source)).toEqual(observed.map(([,text])=>text).sort());
},900_000);
