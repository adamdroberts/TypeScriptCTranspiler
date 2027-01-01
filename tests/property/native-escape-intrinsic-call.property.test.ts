import {expect,test} from 'bun:test';
import {finiteEvalScriptSourceGraph} from '../test262/native-host';
import {runtimeGlobalBindings} from '../../src/global-bindings';

/* A member a builtin does not have reads as an unmodelled native value, and
 * calling it is a native call: the native may call what its receiver and
 * arguments reach, which the analysis models as one escape. That escape calls
 * every reachable callable with an abstract List of native values, the
 * builtin receiver itself included. Such a call runs no unknown program code:
 * converting a native value (Number, BigInt, Symbol: ToPrimitive, ES2026
 * 7.1.1), calling a Proxy whose handler is a native value (10.5.12-13) and
 * resolving a Promise with a native value (27.2.1.3.2) only reach callables
 * the escape already calls. The caller's global bindings therefore keep their
 * values, while a program callable an argument reaches still runs. Each
 * program's final eval selects a source by what a read observed; the
 * discovery loop must reach exactly the sources evaluation can select. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/native-escape-intrinsic-call/main.js',source:program,goal:'script'}],[],'test262');
 expect(graph.error).toBeNull();
 return graph.directEvalSources.map(source=>source.source).filter(source=>source==='T;'||source==='F;');
}

// Every global binding the runtime defines whose name is an identifier.
const globals=[...runtimeGlobalBindings.keys()].filter(name=>/^[A-Za-z_$][\w$]*$/.test(name));
const prelude='var mainValue = "main";\nvar marker = {token: 83};\n';

test('an absent builtin member called with an object leaves the caller\'s globals exact',()=>{
 const imprecise:string[]=[];
 for(const name of globals){
  const program=`${prelude}try { ${name}.method(marker); } catch (error) {}\neval(mainValue === "main" ? "T;" : "F;");\n`;
  const sources=discovered(program);
  if(sources.length!==1||sources[0]!=='T;')imprecise.push(`${name}: ${JSON.stringify(sources)}`);
 }
 expect(imprecise).toEqual([]);
},900_000);

test('a program valueOf the escape reaches still runs',()=>{
 for(const name of ['BigInt','Number','Symbol','Proxy','Promise']){
  const program=`var mainValue = "main";\nvar marker = {valueOf() { mainValue = "changed"; return 1; }, then(resolve) { mainValue = "changed"; }};\ntry { ${name}.method(marker); } catch (error) {}\neval(mainValue === "main" ? "T;" : "F;");\n`;
  expect({name,sources:[...discovered(program)].sort()}).toEqual({name,sources:['F;','T;']});
 }
},900_000);

test('every absent builtin member called in one program keeps the caller exact',()=>{
 let program=prelude;
 for(const name of globals)program+=`try { ${name}.method(marker, ${name}); } catch (error) {}\n`;
 program+='eval(mainValue === "main" ? "T;" : "F;");\n';
 expect(discovered(program)).toEqual(['T;']);
},900_000);

/* Each native call that receives an object records a native write of it, with
 * that call as origin. A read through a capture view keeps at most
 * CAPTURE_ORIGIN_BOUND origins and then widens to one origin-free atom, which
 * must stay a native value: past the bound the object's conversion methods are
 * still its own or natives, so converting it runs no unknown code. */
const conversions=['Symbol(marker)','"" + marker','clearTimeout(marker)','Number(marker)'];
function nativeCalls(width:number):string{let calls='';for(let index=0;index<width;index++)calls+=`try { Object.member${index}(marker); } catch (error) {}\n`;return calls;}

test('native writes of one object past the origin bound keep its conversion exact',()=>{
 for(const conversion of conversions)for(const width of [8,40]){
  const program=`${prelude}${nativeCalls(width)}try { ${conversion}; } catch (error) {}\neval(mainValue === "main" ? "T;" : "F;");\n`;
  expect({conversion,width,sources:discovered(program)}).toEqual({conversion,width,sources:['T;']});
 }
},900_000);

test('past the origin bound the object\'s own valueOf still runs',()=>{
 const program=`var mainValue = "main";\nvar marker = {valueOf() { mainValue = "changed"; return 1; }};\n${nativeCalls(40)}try { Number(marker); } catch (error) {}\neval(mainValue === "main" ? "T;" : "F;");\n`;
 expect([...discovered(program)].sort()).toEqual(['F;','T;']);
},900_000);

test('two hundred native writes of one object keep its conversion exact',()=>{
 const program=`${prelude}${nativeCalls(200)}try { "" + marker; } catch (error) {}\neval(mainValue === "main" ? "T;" : "F;");\n`;
 expect(discovered(program)).toEqual(['T;']);
},900_000);

/* JSON.parse (ES2026 25.5.1) of a String the analysis cannot resolve, with no
 * callable reviver, runs no program code: it makes a fresh tree of ordinary
 * objects, arrays and primitives, or throws a SyntaxError. A program member of
 * %Object.prototype% or %Array.prototype% that a later access of the result
 * calls, and a callable reviver, still run. */
// Two random code units: any of them, "{}" and "[]" included, so the
// analysis cannot resolve the text. (%Object% owns exactly its spec members,
// so `Object.member0()` always throws and no longer leaves text unresolved.)
const unresolvedText='var mainValue = "main";\nvar text;\ntext = String.fromCharCode(Math.random() * 128 | 0, Math.random() * 128 | 0);\n';
const parses:[string,string,readonly string[]][]=[
 ['top-level parse','try { JSON.parse(text); } catch (error) {}\n',['T;']],
 ['parse after an await','async function parse() { return JSON.parse(await Promise.resolve(text)); }\nparse();\n',['T;']],
 ['parse with an undefined reviver','try { JSON.parse(text, undefined); } catch (error) {}\n',['T;']],
 ['Object.prototype member of the result','Object.prototype.valueOf = function () { mainValue = "changed"; return 1; };\ntry { +JSON.parse(text); } catch (error) {}\n',['F;','T;']],
 ['Array.prototype member of the result','Array.prototype.join = function () { mainValue = "changed"; return ""; };\ntry { String(JSON.parse(text)); } catch (error) {}\n',['F;','T;']],
 ['callable reviver','try { JSON.parse(text, function (key, value) { mainValue = "changed"; return value; }); } catch (error) {}\n',['F;','T;']],
];

test('JSON.parse of an unresolved String runs only what it reaches',()=>{
 for(const [label,body,expected] of parses){
  const program=`${unresolvedText}${body}eval(mainValue === "main" ? "T;" : "F;");\n`;
  expect({label,sources:[...discovered(program)].sort()}).toEqual({label,sources:[...expected]});
 }
},900_000);

/* In `C.resolve(...)` the receiver is a value of C whose prototype chain
 * supplies `resolve`: a global Promise binding that also held other objects
 * (none with `resolve`) calls only %Promise%'s static; an ordinary object is no
 * constructor, so NewPromiseCapability throws before any call; a native
 * escape that calls the static with a native receiver runs no unknown code; a
 * program constructor that owns `resolve` still runs as NewPromiseCapability(C). */
const redefinedPromise='var mainValue = "main";\nvar host = globalThis, define = Object.defineProperty, saved = Object.getOwnPropertyDescriptor(host, "Promise");\ndefine(host, "Promise", {value: {get method() { return function () {}; }}, writable: true, configurable: true});\ndefine(host, "Promise", {value: 17, writable: true, configurable: true});\ndefine(host, "Promise", saved);\n';
const promiseStatics:[string,string,readonly string[]][]=[
 ['top-level static','try { Promise.resolve(1); } catch (error) {}\n',['T;']],
 ['static after an await','async function settle() { return await Promise.resolve(1); }\nsettle();\n',['T;']],
 ['every static','for (const name of ["reject", "all", "race"]) {}\ntry { Promise.reject(1).catch(function () {}); Promise.all([]); Promise.race([]); } catch (error) {}\n',['T;']],
 ['ordinary object owning resolve','var holder = {resolve: saved.value.resolve};\nObject.member0(holder);\ntry { holder.resolve(1); } catch (error) {}\n',['T;']],
 ['native escape reaching resolve','Object.member0({resolve: saved.value.resolve, reject: saved.value.reject});\n',['T;']],
 // %Object% has no member0, so the call throws a TypeError before it reaches
 // the object: nothing calls its construct function (Node 26 gives T).
 ['absent Object member given a program constructor','try { Object.member0({resolve: saved.value.resolve, construct: function (executor) { mainValue = "changed"; }}); } catch (error) {}\n',['T;']],
 ['program constructor owning resolve','define(host, "Promise", {value: function (executor) { mainValue = "changed"; }, writable: true, configurable: true});\nPromise.resolve = saved.value.resolve;\ndefine(host, "Promise", saved);\nasync function settle() { return await Promise.resolve(1); }\nsettle();\n',['F;','T;']],
];

test('a Promise static called through a redefined binding runs only its constructor',()=>{
 for(const [label,body,expected] of promiseStatics){
  const program=`${redefinedPromise}${body}eval(mainValue === "main" ? "T;" : "F;");\n`;
  expect({label,sources:[...discovered(program)].sort()}).toEqual({label,sources:[...expected]});
 }
},900_000);
