import {expect,test} from 'bun:test';
import {finiteEvalScriptSourceGraph} from '../test262/native-host';

/* A WeakMap or WeakSet keeps its entries in [[WeakMapData]] or
 * [[WeakSetData]] (ES2026 24.3, 24.4). Its set, add, get, has, delete,
 * getOrInsert and getOrInsertComputed run no program code except
 * getOrInsertComputed's callback: they store or look up the value (a key
 * that CanBeHeldWeakly, 9.13, rejects makes set, add and getOrInsert* throw
 * a TypeError and makes get, has and delete answer undefined or false). The
 * constructors call the current set or add for each element of their
 * iterable (24.3.1.1, 24.4.1.1). So a value stored in a weak collection is
 * not handed to unknown code: its fields (and a built-in's name) stay known.
 * The prototypes own exactly the members 24.3.3 and 24.4.3 define.
 *
 * Each program's final eval selects a source by what it observed; every
 * expected source is Node 26's (the test262 host's engine) for the same
 * program. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/weak-collection-source/main.js',source:program,goal:'script'}],[],'test262');
 expect({program,error:graph.error}).toEqual({program,error:null});
 return [...new Set(graph.directEvalSources.map(source=>source.source).filter(source=>source==='T;'||source==='F;'||source==='X;'))].sort();
}

/** [name, program, the source Node evaluates, whether the analysis must
 * select only it]. A case is exact when no program code, unknown value or
 * undecided lookup decides its condition. */
const cases:readonly (readonly [string,string,string,boolean])[]=[
 ['a stored value keeps its fields','var o={n:1};var m=new WeakMap();m.set({},o);eval(o.n===1?"T;":"F;");','T;',true],
 ['a built-in stored as a value keeps its name','var m=new WeakMap();m.set({},Int8Array);eval(Int8Array.name==="Int8Array"?"T;":"F;");','T;',true],
 ['a WeakSet element keeps its fields','var o={n:1};var s=new WeakSet();s.add(o);eval(o.n===1?"T;":"F;");','T;',true],
 ['get returns the stored value','var k={};var m=new WeakMap([[k,1]]);eval(m.get(k)===1?"T;":"F;");','T;',false],
 ['has sees the added object','var s=new WeakSet(),o={};s.add(o);eval(s.has(o)?"T;":"F;");','T;',false],
 ['set with a primitive key throws TypeError','var r;try{new WeakMap().set(1,2);r="T;";}catch(e){r=e instanceof TypeError?"F;":"X;";}eval(r);','F;',false],
 ['add with a string throws TypeError','var r;try{new WeakSet().add("s");r="T;";}catch(e){r=e instanceof TypeError?"F;":"X;";}eval(r);','F;',false],
 ['a registered symbol cannot be held weakly','var r;try{new WeakMap().set(Symbol.for("x"),1);r="T;";}catch(e){r="F;";}eval(r);','F;',false],
 ['an unregistered symbol can be held weakly','var r;try{new WeakMap().set(Symbol("x"),1);r="T;";}catch(e){r="F;";}eval(r);','T;',false],
 ['get with a primitive key returns undefined','var r;try{r=new WeakMap().get(1)===undefined?"T;":"X;";}catch(e){r="F;";}eval(r);','T;',false],
 ['getOrInsertComputed calls its callback','var m=new WeakMap(),k={};eval(m.getOrInsertComputed(k,function(){return "T;";}));','T;',false],
 ['the constructor calls the current set','var src="F;";WeakMap.prototype.set=function(){src="T;";return this;};new WeakMap([[{},1]]);eval(src);','T;',false],
 ['the constructor calls the current add','var src="F;";WeakSet.prototype.add=function(){src="T;";return this;};new WeakSet([{}]);eval(src);','T;',false],
 ['WeakMap.prototype own keys','eval(Object.getOwnPropertyNames(WeakMap.prototype).sort().join()==="constructor,delete,get,getOrInsert,getOrInsertComputed,has,set"?"T;":"F;");','T;',false],
 ['WeakSet.prototype own keys','eval(Object.getOwnPropertyNames(WeakSet.prototype).sort().join()==="add,constructor,delete,has"?"T;":"F;");','T;',false],
 ['WeakMap.prototype has no iteration','eval(typeof WeakMap.prototype.clear+typeof WeakMap.prototype.forEach+typeof WeakMap.prototype[Symbol.iterator]==="undefinedundefinedundefined"?"T;":"F;");','T;',true],
 ['toStringTag','eval(Object.prototype.toString.call(new WeakSet())+WeakMap.prototype[Symbol.toStringTag]==="[object WeakSet]WeakMap"?"T;":"F;");','T;',false],
 ['WeakMap without new throws','var r;try{WeakMap();r="T;";}catch(e){r=e instanceof TypeError?"F;":"X;";}eval(r);','F;',false],
 ['delete then get','var k={},m=new WeakMap([[k,1]]);m.delete(k);eval(m.get(k)===undefined?"T;":"F;");','T;',false],
];

for(const [name,program,actual,exact]of cases)test(name,()=>{
 const sources=discovered(program);
 expect({program,sound:sources.includes(actual)}).toEqual({program,sound:true});
 if(exact)expect({program,sources}).toEqual({program,sources:[actual]});
});

test('the TypedArray harness keeps constructor names known',()=>{
 // harness/sm/non262-TypedArray-shell.js records each shared constructor's
 // base in a WeakMap; another Realm's global read by such a name is that
 // Realm's constructor, never its eval, and each name is evaluated as is.
 const program='var shared=new WeakMap();for(var c of [Int8Array,Float64Array]){class S extends Object.getPrototypeOf(c){}shared.set(S,c);}var g=$262.createRealm().global;for(var c of [Int8Array,Float64Array]){var o=g[c.name].of(1);eval(c.name+";");}';
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/weak-collection-source/names.js',source:program,goal:'script'}],[],'test262');
 expect({error:graph.error,sources:[...new Set(graph.directEvalSources.map(source=>source.source))].sort()}).toEqual({error:null,sources:['Float64Array;','Int8Array;']});
});
