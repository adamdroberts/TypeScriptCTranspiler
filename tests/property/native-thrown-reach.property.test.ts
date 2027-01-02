import {expect,test} from "bun:test";
import {finiteEvalScriptSourceGraph} from "../test262/native-host";

/* What a callback throws while a built-in is running it reaches that
 * built-in only as an abrupt completion. The built-in propagates it
 * (ReturnIfAbrupt), or a Promise keeps it as a rejection reason and passes it
 * to reaction handlers (ES2026 27.2.1.3.1, 27.2.2.1). No built-in calls the
 * thrown value, reads a property of it, or calls its "constructor". So a
 * thrown object's constructor does not become a callable that natives may
 * call with any receiver. The thrown object itself may be handed back, and
 * the program may then read, call and mutate what it reaches.
 *
 * `never` is a global function only the program can call. A source a test
 * may select only if `never` runs detects analysis that treats it as called;
 * a global the analysis believes natives may write leaves the source
 * unproven, which the supported-program check reports.
 * Every program declares the names its sources read. Every expected source
 * is Node 26's for the same program. */

function sources(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:"/virtual/native-thrown-reach/main.js",source:program,goal:"script"}],[],"test262");
 expect({program,error:graph.error}).toEqual({program,error:null});
 return [...new Set(graph.directEvalSources.map(source=>source.source).filter(source=>/^([TF]\d?|"concat");$/.test(source)))].sort();
}

const selfConstructing="function E(m){if(!(this instanceof E))return new E(m);this.message=m;}";
const neverWhenCalled="function E(m){if(!(this instanceof E)){never();return new E(m);}this.message=m;}";
// The Test262 harness's sameValue path: a Test262Error-shaped constructor
// thrown from a function a Proxy's get trap calls (staging/sm/Array/species.js).
const check="function check(a){if(a===true)return;throw new E(\"x\"+String(a));}";

/** [name, program, the sources Node evaluates, whether the analysis must
 * find only those]. */
const cases:readonly (readonly [string,string,readonly string[],boolean])[]=[
 ["a self-constructing error a Proxy trap may throw during concat",`var T,F,T1,F1,r="T;";function never(){r="F;";}${selfConstructing}var a=new Proxy({0:1,length:1},{get(t,n){if(n==="q")throw new E("x");return t[n];}});try{Array.prototype.concat.call(a);}catch(e){}eval(r);`,["T;"],true],
 ["the harness check in a trap of a Proxy that concat reads through its own method",`${selfConstructing}${check}function test(funcName,args){var a=new Proxy({0:1,1:2,length:2,[funcName]:Array.prototype[funcName]},{get(that,name){check(name!=="constructor");return that[name];}});var b=a[funcName](...args);eval(\`"\${funcName}";\`);}test("concat",[]);`,["\"concat\";"],true],
 ["a self-constructing error thrown from a map callback",`var T,F,T1,F1,r="T;";function never(){r="F;";}${selfConstructing}try{[1].map(function(){throw new E("x");});}catch(e){}eval(r);`,["T;"],true],
 ["a caught error's constructor called by the program",`var T,F,T1,F1,r="T;";function never(){r="F;";}${neverWhenCalled}try{[1].map(function(){throw new E("x");});}catch(e){e.constructor.call(undefined,"y");}eval(r);`,["F;"],false],
 ["a rejection reason's method called by a catch handler",`var T,F,T1,F1,r="T;";var o={f(){r="F;";}};Promise.resolve().then(function(){throw o;}).catch(function(e){e.f();eval(r);});`,["F;"],false],
 ["a rejection reason's nested member mutated by a catch handler",`var T,F,T1,F1,r="T;";var inner={s:"T1;"};Promise.resolve().then(function(){throw {inner:inner};}).catch(function(e){e.inner.s="F1;";eval(inner.s);});`,["F1;"],false],
 ["a rejection reason's constructor called by a catch handler",`var T,F,T1,F1,r="T;";function never(){r="F;";}function E(){if(!new.target)never();}Promise.resolve().then(function(){throw new E();}).catch(function(e){e.constructor();eval(r);});`,["F;"],false],
];

for(const [name,program,actual,exact]of cases)test(name,()=>{
 const found=sources(program);
 expect({program,missing:actual.filter(source=>!found.includes(source))}).toEqual({program,missing:[]});
 if(exact)expect({program,found}).toEqual({program,found:[...actual].sort()});
});
