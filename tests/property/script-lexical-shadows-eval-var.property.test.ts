import {expect,test} from 'bun:test';
import {finiteEvalScriptSourceGraph} from '../test262/native-host';

/* A sloppy direct eval in global code declares its vars and functions as
 * deletable properties of the global object (EvalDeclarationInstantiation,
 * ES2026 19.2.1.3). A later Script may then declare the same name with let
 * or const (GlobalDeclarationInstantiation, 16.1.7, only rejects a
 * non-configurable global property), and ResolveBinding finds the global
 * declarative record first: a read of the name after that Script yields
 * the Script's value. Each program's last eval selects a source by what the
 * read observed; the discovery loop the compiler runs must reach the
 * source that evaluation itself selects. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/script-shadow/main.js',source:program,goal:'script'}],[],'test262');
 expect(graph.error).toBeNull();
 return graph.directEvalSources.map(source=>source.source);
}

const declarations=[(name:string)=>`var ${name} = 31;`,(name:string)=>`function ${name}() { return 31; }`];
const lexicals=['let','const'];
const reads=[(name:string)=>`${name} === "lv"`,(name:string)=>`typeof ${name} === "string"`];

test('a Script lexical declaration shadows an eval-declared global var for later reads',()=>{
 for(const declaration of declarations)for(const lexical of lexicals)for(const read of reads)for(const same of [true,false]){
  const name='shadowed',script=`${lexical} ${same?name:'other'} = "lv";`;
  const program=`eval(${JSON.stringify(declaration(name))});\n$262.evalScript(${JSON.stringify(script)});\neval(${read(name)} ? "T;" : "F;");\n`;
  // The Script's binding is the one found exactly when it declares the name.
  const expected=same?'T;':'F;';
  expect({program,reached:discovered(program).includes(expected)}).toEqual({program,reached:true});
 }
},900_000);

test('a read that runs before the Script does not see its lexical',()=>{
 for(const declaration of declarations)for(const lexical of lexicals)for(const read of reads){
  const name='shadowed';
  const program=`eval(${JSON.stringify(declaration(name))});\nvar before = ${read(name)};\n$262.evalScript(${JSON.stringify(`${lexical} ${name} = "lv";`)});\neval(before ? "T;" : "F;");\n`;
  // Before the Script runs the name is the eval's var: 31 or a function.
  const sources=discovered(program);
  expect({program,sources:sources.filter(source=>source==='T;'||source==='F;')}).toEqual({program,sources:['F;']});
 }
},900_000);

test('many shadowed names stay sound',()=>{
 const width=100;let program='';
 for(let index=0;index<width;index++)program+=`eval("var n${index} = ${index};");\n`;
 program+=`$262.evalScript(${JSON.stringify(Array.from({length:width},(_,index)=>`let n${index} = "s${index}";`).join(' '))});\n`;
 program+=`eval(n${width-1} === "s${width-1}" && n0 === "s0" ? "T;" : "F;");\n`;
 expect(discovered(program)).toContain('T;');
},900_000);
