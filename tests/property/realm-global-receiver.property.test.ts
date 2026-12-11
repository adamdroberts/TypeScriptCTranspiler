import {expect,test} from 'bun:test';
import {finiteEvalScriptSourceGraph} from '../test262/native-host';

/* Each Realm has its own global object (CreateRealm, InitializeHostDefinedRealm,
 * ES2026 9.3): a native that receives another Realm's global object as its
 * receiver or argument, and may store under any key of it, changes that
 * object's properties only. The calling Realm's global bindings keep their
 * values; the other Realm still sees what the native stored. Each program's
 * final eval selects a source by what a read observed; the discovery loop
 * must reach exactly the sources evaluation can select. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/realm-global-receiver/main.js',source:program,goal:'script'}],[],'test262');
 expect(graph.error).toBeNull();
 return graph.directEvalSources.map(source=>source.source).filter(source=>source==='T;'||source==='F;');
}

// Natives of the other Realm that receive its global object.
const calls=[
 'other.global.hasOwnProperty.bind(other.global)("x");',
 'other.global.hasOwnProperty.call(other.global, "x");',
 'other.global.Object.keys(other.global);',
 'other.global.Array.prototype.push.call(other.global, 5);',
];
// Reads of the calling Realm's own globals.
const observations=[
 'typeof Object.defineProperty === "function"',
 'mainValue === "main"',
 'globalThis.mainValue === "main"',
];

test('a native given another Realm\'s global object leaves the caller\'s globals exact',()=>{
 for(const call of calls)for(const observation of observations){
  const program=`var mainValue = "main";\nvar other = $262.createRealm();\n${call}\neval(${observation} ? "T;" : "F;");\n`;
  expect({program,sources:discovered(program)}).toEqual({program,sources:['T;']});
 }
},900_000);

test('the other Realm reads what a native stored on its global object',()=>{
 const program='var other = $262.createRealm();\nother.global.Array.prototype.push.call(other.global, 5);\neval(other.global[0] === 5 ? "T;" : "F;");\n';
 expect(discovered(program)).toContain('T;');
},900_000);

test('many Realms given their global objects keep the caller exact',()=>{
 const width=48;let program='var mainValue = "main";\n';
 for(let index=0;index<width;index++)program+=`var realm${index} = $262.createRealm();\nrealm${index}.global.hasOwnProperty.bind(realm${index}.global)("k${index}");\n`;
 program+='eval(mainValue === "main" && typeof Object.defineProperty === "function" ? "T;" : "F;");\n';
 expect(discovered(program)).toEqual(['T;']);
},900_000);
