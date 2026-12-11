import {expect,test} from 'bun:test';
import {finiteEvalScriptSourceGraph} from '../test262/native-host';

/* NewPromiseCapability(C) for an ordinary program constructor C (ES2026
 * 27.2.1.5): Construct(C, « executor ») with a GetCapabilitiesExecutor
 * closure that records the resolve and reject functions C passes to it.
 * Promise.resolve and Promise.reject with such a C (27.2.4.7-27.2.4.8) then
 * call the recorded function with their argument, and `then` with C as the
 * species (27.2.5.4) settles C's object through them. C's own code, and the
 * functions it records, run exactly where they are reached; a C that never
 * calls the executor makes the static throw a TypeError. Each program's final
 * eval selects a source by what a read observed; the discovery loop must
 * reach exactly the sources evaluation can select. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/promise-capability-constructor/main.js',source:program,goal:'script'}],[],'test262');
 expect(graph.error).toBeNull();
 return [...graph.directEvalSources.map(source=>source.source).filter(source=>source==='T;'||source==='F;')].sort();
}

// Constructors by what their body does, with the outcome of a final
// `mainValue === "main"` read after the static settles.
const constructors:[string,string,readonly string[]][]=[
 ['records quiet functions','function C(executor) { executor(function () {}, function () {}); }',['T;']],
 ['writes in its body','function C(executor) { mainValue = "changed"; executor(function () {}, function () {}); }',['F;','T;']],
 ['records a writing resolve','function C(executor) { executor(function (value) { mainValue = value; }, function () {}); }',['F;','T;']],
 ['records a writing reject','function C(executor) { executor(function () {}, function (reason) { mainValue = reason; }); }',['F;','T;']],
];
const statics=['resolve','reject'];

test('Promise statics construct an ordinary constructor and call what it records',()=>{
 for(const [label,constructor,expected] of constructors)for(const member of statics){
  const program=`var mainValue = "main";\n${constructor}\nC.${member} = Promise.${member};\nC.${member}("changed");\neval(mainValue === "main" ? "T;" : "F;");\n`;
  const writesThrough=label==='records a writing resolve'&&member==='reject'||label==='records a writing reject'&&member==='resolve';
  expect({label,member,sources:discovered(program)}).toEqual({label,member,sources:writesThrough?['T;']:[...expected]});
 }
},900_000);

test('a constructor that never calls the executor makes the static throw',()=>{
 const program='var mainValue = "main";\nfunction C(executor) {}\nC.resolve = Promise.resolve;\ntry { C.resolve(1); } catch (error) { mainValue = error instanceof TypeError ? "threw" : "other"; }\neval(mainValue === "threw" ? "T;" : "F;");\n';
 expect(discovered(program)).toContain('T;');
});

test('the static returns the object the constructor made',()=>{
 const program='function C(executor) { executor(function () {}, function () {}); this.tag = "made"; }\nC.resolve = Promise.resolve;\nvar made = C.resolve(1);\neval(made.tag === "made" ? "T;" : "F;");\n';
 expect(discovered(program)).toContain('T;');
});

test('then with an ordinary constructor as species settles through its recorded resolve',()=>{
 for(const [label,constructor,expected] of constructors){
  const program=`var mainValue = "main";\n${constructor}\nC[Symbol.species] = C;\nvar source = Promise.resolve("changed");\nsource.constructor = C;\nsource.then(function (value) { return value; });\neval(mainValue === "main" ? "T;" : "F;");\n`;
  // The recorded reject runs only for a rejected source.
  expect({label,sources:discovered(program)}).toEqual({label,sources:label==='records a writing reject'?['T;']:[...expected]});
 }
},900_000);

test('sixty-four ordinary constructors in one program stay exact',()=>{
 let program='var mainValue = "main";\n';
 for(let index=0;index<64;index++)program+=`function C${index}(executor) { executor(function () {}, function () {}); }\nC${index}.resolve = Promise.resolve;\nC${index}.resolve(${index});\n`;
 program+='eval(mainValue === "main" ? "T;" : "F;");\n';
 expect(discovered(program)).toEqual(['T;']);
},900_000);
