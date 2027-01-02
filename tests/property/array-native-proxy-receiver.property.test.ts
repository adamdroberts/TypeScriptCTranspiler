import {expect,test} from "bun:test";
import {finiteEvalScriptSourceGraph} from "../test262/native-host";

/* An Array.prototype method that stores nothing into its receiver (concat,
 * slice, map, filter and the other non-mutating members, ES2026 23.1.3)
 * performs no [[Set]], [[DefineOwnProperty]] or [[Delete]] on it, whatever
 * kind of object it is. On a Proxy it calls only the traps its reads reach
 * ([[Get]], [[HasProperty]], ...), and those run as the program's own trap
 * invocations. So a Proxy of an Array receives no native shape mutation from
 * such a call, which would otherwise reach the global object and every
 * global binding. A method that does store (push, reverse) still runs the
 * Proxy's set and defineProperty traps, and a read trap still runs.
 *
 * Every program declares the names its sources read. Every expected source
 * is Node 26's for the same program. */

function sources(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:"/virtual/array-native-proxy-receiver/main.js",source:program,goal:"script"}],[],"test262");
 expect({program,error:graph.error}).toEqual({program,error:null});
 return [...new Set(graph.directEvalSources.map(source=>source.source).filter(source=>/^[TF];$/.test(source)))].sort();
}

const prelude="var T,F,r=\"T;\";function never(){r=\"F;\";}";

/** [name, program, the sources Node evaluates, whether the analysis must
 * find only those]. */
const cases:readonly (readonly [string,string,readonly string[],boolean])[]=[
 ["concat on a forwarding Proxy of an Array",`${prelude}var a=new Proxy([1,2],{get(t,n){return t[n];}});Array.prototype.concat.call(a);eval(r);`,["T;"],true],
 ["slice, map and filter on a forwarding Proxy of an Array",`${prelude}var a=new Proxy([1,2],{get(t,n){return t[n];}});a.slice(0);a.map(function(x){return x;});a.filter(function(x){return x;});eval(r);`,["T;"],true],
 ["concat with an argument on a Proxy whose trap branches",`${prelude}var a=new Proxy([1,2],{get(t,n){if(n==="q")1;return t[n];}});a.concat([3]);eval(r);`,["T;"],true],
 ["a get trap concat reaches still runs",`${prelude}var a=new Proxy([1,2],{get(t,n){if(n==="constructor")r="F;";return t[n];}});a.concat();eval(r);`,["F;"],false],
 ["push still runs a defineProperty trap",`${prelude}var a=new Proxy([1,2],{defineProperty(t,k,d){r="F;";return Reflect.defineProperty(t,k,d);}});Array.prototype.push.call(a,3);eval(r);`,["F;"],false],
 ["reverse still runs a set trap",`${prelude}var a=new Proxy([1,2],{set(t,k,v,rc){r="F;";return Reflect.set(t,k,v);}});a.reverse();eval(r);`,["F;"],false],
];

for(const [name,program,actual,exact]of cases)test(name,()=>{
 const found=sources(program);
 expect({program,missing:actual.filter(source=>!found.includes(source))}).toEqual({program,missing:[]});
 if(exact)expect({program,found}).toEqual({program,found:[...actual].sort()});
});
