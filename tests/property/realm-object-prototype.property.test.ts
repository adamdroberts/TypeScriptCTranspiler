import {expect,test} from 'bun:test';
import {finiteEvalScriptSourceGraph} from '../test262/native-host';

/* Another Realm's %Object.prototype% is that Realm's intrinsic (CreateIntrinsics,
 * ES2026 9.3.2): a property that read reaches through it, where the analysis
 * cannot order the Realm's own writes, is that Realm's builtin, never unknown
 * program code. Calling such a value runs no program code of the caller's
 * Realm, so the caller's global bindings keep their values; a member the
 * program itself stores there is still read. Each program's final eval selects
 * a source by what a read observed; the discovery loop must reach exactly the
 * sources evaluation can select. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/realm-object-prototype/main.js',source:program,goal:'script'}],[],'test262');
 expect(graph.error).toBeNull();
 return graph.directEvalSources.map(source=>source.source).filter(source=>source==='T;'||source==='F;');
}

// Functions another Realm's Script defines and the caller reads through that
// Realm's global object.
const definitions=[
 'globalThis.reader = function () { return 1; };',
 'var reader = function () { return 1; };',
 'function reader() { return globalThis; }',
];
// Reads of the calling Realm's own globals.
const observations=[
 'typeof Object.defineProperty === "function"',
 'mainValue === "main"',
 'globalThis.mainValue === "main"',
];

test('calling another Realm\'s function through its global object leaves the caller\'s globals exact',()=>{
 for(const definition of definitions)for(const observation of observations){
  const program=`var mainValue = "main";\nvar other = $262.createRealm();\nother.evalScript(${JSON.stringify(definition)});\nother.global.reader();\neval(${observation} ? "T;" : "F;");\n`;
  expect({program,sources:discovered(program)}).toEqual({program,sources:['T;']});
 }
},900_000);

test('a member the program stores on another Realm\'s Object.prototype is read',()=>{
 const program='var other = $262.createRealm();\nother.evalScript("Object.prototype.extra = function () { return \\"x\\"; };");\neval(other.global.extra() === "x" ? "T;" : "F;");\n';
 expect(discovered(program)).toContain('T;');
},900_000);

test('many Realms called through their global objects keep the caller exact',()=>{
 const width=50;let program='var mainValue = "main";\n';
 for(let index=0;index<width;index++)program+=`var realm${index} = $262.createRealm();\nrealm${index}.evalScript("var reader = function () { return ${index}; };");\nrealm${index}.global.reader();\n`;
 program+='eval(mainValue === "main" && typeof Object.defineProperty === "function" ? "T;" : "F;");\n';
 expect(discovered(program)).toEqual(['T;']);
},900_000);
