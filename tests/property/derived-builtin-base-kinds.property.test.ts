import {expect,test} from "bun:test";
import {finiteEvalScriptSourceGraph} from "../test262/native-host";

/* A derived class whose base is a builtin allocates its instance through
 * that builtin's [[Construct]] (ES2026 10.2.1.3 step 6.a), so the instance
 * has the builtin's own-property algorithms: an Array exotic object's
 * [[DefineOwnProperty]] (10.4.2.1) or an ordinary object's, neither of which
 * runs user code for a write at an unproven key. That holds whether the
 * base is reached by an implicit constructor's delegation or by an explicit
 * super(), including the construction ArraySpeciesCreate (23.1.3.x) makes
 * through a subclass. A write that reaches a setter on the subclass's
 * prototype still runs it. A global function nothing calls detects a write
 * the analysis treats as unknown code (which may call it).
 *
 * Each program's final eval selects a source by what it observed; every
 * expected source is Node 26's for the same program. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:"/virtual/derived-builtin-base-kinds/main.js",source:program,goal:"script"}],[],"test262");
 expect({program,error:graph.error}).toEqual({program,error:null});
 return [...new Set(graph.directEvalSources.map(source=>source.source).filter(source=>source==="T;"||source==="F;"||source==="X;"))].sort();
}

/** [name, program, the source Node evaluates, whether the analysis must
 * select only it]. */
const cases:readonly (readonly [string,string,string,boolean])[]=[
 ["an explicit super() to Array gives its instance Array writes","var r=\"T;\";function never(){r=\"F;\";}class C extends Array{constructor(){super(3);}}var a=new C();a[String(Math.floor(Math.random()))]=1;eval(r);","T;",true],
 ["an explicit super() to Map gives its instance ordinary writes","var r=\"T;\";function never(){r=\"F;\";}class M extends Map{constructor(){super();}}var m=new M();m[String(Math.random())]=1;eval(r);","T;",true],
 ["a species construction through an implicit constructor runs no code when written","var r=\"T;\";function never(){r=\"F;\";}class C extends Array{}var b=new C(1,2).concat();eval(r);","T;",true],
 ["a species construction through an explicit constructor runs no code when written","var r=\"T;\";function never(){r=\"F;\";}class C extends Array{constructor(...a){super(...a);}}var b=new C(1,2).map(x=>x);eval(r);","T;",true],
 ["a prototype setter on an Array subclass still runs","var r=\"T;\";class C extends Array{constructor(){super(2);}set x(v){r=\"F;\";}}var a=new C();a[Math.random()<2?\"x\":\"y\"]=1;eval(r);","F;",false],
 ["a species getter returning Date constructs a Date","var r=\"T;\";class D extends Array{static get [Symbol.species](){return Date;}}var b=new D(1,2).map(x=>x);eval(b instanceof Date?\"T;\":\"F;\");","T;",false],
 ["eval sources interpolating a method name stay finite","var a,b,r=\"T;\";function test(funcName,args){eval(`class ${funcName}Class extends Array{}\\na=new ${funcName}Class(1,2);b=a[funcName](...args);`);}test(\"concat\",[]);test(\"map\",[x=>x*2]);eval(r);","T;",false],
];

for(const [name,program,actual,exact]of cases)test(name,()=>{
 const sources=discovered(program);
 expect({program,sound:sources.includes(actual)}).toEqual({program,sound:true});
 if(exact)expect({program,sources}).toEqual({program,sources:[actual]});
});
