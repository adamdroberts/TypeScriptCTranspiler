import {expect,test} from "bun:test";
import {finiteEvalScriptSourceGraph} from "../test262/native-host";

/* A built-in that calls user code as part of its algorithm does so at one
 * synthetic protocol context per call site. Array.prototype.map and filter
 * call their callback (ES2026 23.1.3.21 step 7.c.ii), and ArraySpeciesCreate
 * constructs the species constructor (10.4.2.3 step 7). Every receiver,
 * callback and result at that site shares the context, as the calls one
 * source site makes share that site. A built-in that unknown code calls
 * inside an escape is placed at the escape point itself. A throw at the
 * context still completes the built-in's own call abruptly, so the catch
 * around that call receives it (ReturnIfAbrupt).
 *
 * The termination case is staging/sm/Array/species.js reduced. An Array
 * method stored on a Proxy target escapes, and a direct eval defines a class
 * extending Array that the escaped method's species step constructs. A
 * context per receiver gave each array a species step created its own
 * escape graph, which created further arrays and contexts without bound.
 * Each test call is wrapped in a try because sameValue throws for a
 * receiver that is not the class's instance, as it does here.
 * The depth case chains many species-creating calls over one array.
 * Every expected source is Node 26's for the same program. */

function sources(program:string,pattern:RegExp):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:"/virtual/native-protocol-step/main.js",source:program,goal:"script"}],[],"test262");
 expect({program,error:graph.error}).toEqual({program,error:null});
 return [...new Set(graph.directEvalSources.map(source=>source.source).filter(source=>pattern.test(source)))].sort();
}

const species="function isSame(a,b){return 1/a===1/b;}function sameValue(actual,expected,message){try{if(isSame(actual,expected))return;}catch(error){throw message+error;}throw message;}function test(funcName,args){a=new Proxy({[funcName]:Array.prototype[funcName]},{});b=a[funcName](...args);eval(`\nclass ${funcName}Class extends Array {\n}\na = new ${funcName}Class();\nsameValue(b, ${funcName}Class);\n`);}";
const classSource=(name:string)=>`\nclass ${name}Class extends Array {\n}\na = new ${name}Class();\nsameValue(b, ${name}Class);\n`;
const depth=24;
const chain=Array.from({length:depth},(_,index)=>index%2?".filter(function(x){return true;})":".map(function(x){return x;})").join("");

/** [name, program, the sources Node evaluates, a filter for the sources
 * the case is about, whether the analysis must find only those]. */
const cases:readonly (readonly [string,string,readonly string[],RegExp,boolean])[]=[
 ["an escaping Array method whose species is a class a direct eval defines",`var a,b;${species}try{test("filter",[function(){return true;}]);}catch(e){}try{test("reverse",[]);}catch(e){}`,[classSource("filter"),classSource("reverse")],/^\nclass /,true],
 ["the same escaping method over several receivers and classes",`var a,b;${species}try{test("filter",[function(){return true;}]);}catch(e){}try{test("map",[function(x){return x;}]);}catch(e){}try{test("splice",[0,0]);}catch(e){}try{test("reverse",[]);}catch(e){}`,[classSource("filter"),classSource("map"),classSource("splice"),classSource("reverse")],/^\nclass /,true],
 ["a species constructor's throw at two sites, each reaching its own catch",`var T,T1,F;function C(){throw {s:"T;"};}function D(){throw {t:"T1;"};}var a=[1],u=[2];a.constructor={[Symbol.species]:C};u.constructor={[Symbol.species]:D};try{a.map(function(x){return x;});}catch(e){eval(e.s);}try{u.filter(function(x){return true;});}catch(e){eval(e.t);}`,["T;","T1;"],/^[TF]\d?;$/,true],
 ["a callback's throw at a repeated call reaching the catch around the call",`var T,T1,F;var s="T1;";try{[1,2].filter(function(){throw s;});}catch(e){eval(e);}try{[3].map(function(){throw "T;";});}catch(e){eval(e);}`,["T1;","T;"],/^[TF]\d?;$/,true],
 [`${depth} species-creating calls chained over one array`,`var T,F;var s=[1,2,3]${chain};eval(s.length===3?"T;":"F;");`,["T;"],/^[TF];$/,false],
];

for(const [name,program,actual,pattern,exact]of cases)test(name,()=>{
 const found=sources(program,pattern);
 expect({program,missing:actual.filter(source=>!found.includes(source))}).toEqual({program,missing:[]});
 if(exact)expect({program,found}).toEqual({program,found:[...actual].sort()});
});
