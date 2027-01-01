import {expect,test} from 'bun:test';
import {finiteEvalScriptSourceGraph} from '../test262/native-host';

/* ClassDefinitionEvaluation (ES2026 15.7.14 step 8) accepts a superclass
 * that is null or a constructor whose "prototype" is an Object or null;
 * any other superclass (a plain object, an arrow function, undefined) or
 * prototype (a primitive) throws a TypeError, and no class is created. So
 * a heritage expression that may produce a non-constructor gives the class
 * only its constructor alternatives as parent: an instance of the class has
 * no unknown prototype, and converting it to a string runs no unknown code.
 *
 * Each program's final eval selects a source by what it observed; every
 * expected source is Node 26's (the test262 host's engine) for the same
 * program. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/class-heritage/main.js',source:program,goal:'script'}],[],'test262');
 expect({program,error:graph.error}).toEqual({program,error:null});
 return [...new Set(graph.directEvalSources.map(source=>source.source).filter(source=>source==='T;'||source==='F;'||source==='X;'))].sort();
}

/** [name, program, the source Node evaluates, whether the analysis must
 * select only it]. */
const cases:readonly (readonly [string,string,string,boolean])[]=[
 ['a non-constructor superclass throws a TypeError','var r="T;";try{class S extends Object.prototype{}}catch(e){r=e instanceof TypeError?"F;":"X;";}eval(r);','F;',false],
 ['an arrow function superclass throws a TypeError','var r="T;";try{class S extends (()=>{}){}}catch(e){r=e instanceof TypeError?"F;":"X;";}eval(r);','F;',false],
 ['a primitive prototype throws a TypeError','var r="T;";function F(){}F.prototype=1;try{class S extends F{}}catch(e){r=e instanceof TypeError?"F;":"X;";}eval(r);','F;',false],
 ['extends null leaves a null prototype','class S extends null{};eval(Object.getPrototypeOf(S.prototype)===null?"T;":"F;");','T;',false],
 ['a superclass that may be a non-constructor keeps instances known','var P=Math.random()<2?Object.getPrototypeOf(Int8Array):Object.prototype;class S extends P{};var s=Reflect.construct(Int8Array,[3],S);String(s);eval(Int8Array.name==="Int8Array"?"T;":"F;");','T;',true],
 ['a factory given undefined keeps built-in names known','var b=Math.random()<2?Int8Array:undefined;function sc(base){class S extends Object.getPrototypeOf(base){constructor(){var s=Reflect.construct(base,[3],new.target);String(s);}}return S;}try{new (sc(b))();}catch(e){}eval(Int8Array.name==="Int8Array"?"T;":"F;");','T;',true],
];

for(const [name,program,actual,exact]of cases)test(name,()=>{
 const sources=discovered(program);
 expect({program,sound:sources.includes(actual)}).toEqual({program,sound:true});
 if(exact)expect({program,sources}).toEqual({program,sources:[actual]});
});
