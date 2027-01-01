import {expect,test} from 'bun:test';
import {finiteEvalScriptSourceGraph} from '../test262/native-host';

/* The TypedArray constructors (ES2026 23.2.5.1 step 6) read a first
 * argument that has [[TypedArrayName]] (InitializeTypedArrayFromTypedArray)
 * or [[ArrayBufferData]] (InitializeTypedArrayFromArrayBuffer) through its
 * internal slots: they run none of its methods or getters. Any other object
 * (an ordinary object, a Proxy, an owner a site may also construct as an
 * ordinary object) is iterated or read as an array-like, and a later
 * offset or length argument is converted. A derived class constructor
 * returns its this binding only when its body completes normally or
 * returns undefined (10.2.2 steps 10-12), and a super() through a base
 * whose [[Construct]] always throws (%TypedArray%, 23.2.1.1) constructs no
 * object, so one site constructing both a built-in TypedArray and a
 * %TypedArray%-derived class that returns another object yields only
 * TypedArray instances. A derived constructor whose only SuperCall may not
 * run exactly once before its this binding is observed throws a
 * ReferenceError (GetThisBinding, BindThisValue, 10.2.2 step 12), and one
 * that returns a primitive other than undefined throws a TypeError; a
 * SuperCall in an arrow function uses the enclosing constructor.
 *
 * Each program's final eval selects a source by what it observed; every
 * expected source is Node 26's (the test262 host's engine) for the same
 * program. */

function discovered(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:'/virtual/typed-array-derived-construction/main.js',source:program,goal:'script'}],[],'test262');
 expect({program,error:graph.error}).toEqual({program,error:null});
 return [...new Set(graph.directEvalSources.map(source=>source.source).filter(source=>source==='T;'||source==='F;'||source==='X;'))].sort();
}

/** [name, program, the source Node evaluates, whether the analysis must
 * select only it]. */
const cases:readonly (readonly [string,string,string,boolean])[]=[
 ['a TypedArray argument runs no iterator','var r="T;";var t=new Int8Array(3);t[Symbol.iterator]=function(){r="F;";return [][Symbol.iterator]();};new Uint8Array(t);eval(r);','T;',true],
 ['an ArrayBuffer argument runs no iterator','var r="T;";var b=new ArrayBuffer(8);b[Symbol.iterator]=function(){r="F;";return [][Symbol.iterator]();};new Int8Array(b);eval(r);','T;',true],
 ['a spread TypedArray argument runs no iterator','var r="T;";var t=new Int8Array(3);t[Symbol.iterator]=function(){r="F;";return [][Symbol.iterator]();};var a=[t];new Uint8Array(...a);eval(r);','T;',true],
 ['a Reflect.construct list TypedArray argument runs no iterator','var r="T;";var t=new Int8Array(3);t[Symbol.iterator]=function(){r="F;";return [][Symbol.iterator]();};Reflect.construct(Uint8Array,[t]);eval(r);','T;',true],
 ['a subclass instance is still a TypedArray','var r="T;";class S extends Int8Array{*[Symbol.iterator](){r="F;";}}new Uint8Array(new S(2));eval(r);','T;',true],
 ['an ordinary object argument is iterated','var r="T;";var o={[Symbol.iterator](){r="F;";return [][Symbol.iterator]();}};new Uint8Array(o);eval(r);','F;',false],
 ['an array-like argument reads its length','var r="T;";var o={get length(){r="F;";return 0;}};new Uint8Array(o);eval(r);','F;',false],
 ['a Proxy of a TypedArray is iterated through its get trap','var r="T;";var p=new Proxy(new Int8Array(2),{get(t,k){r="F;";return k==="length"?0:undefined;}});new Uint8Array(p);eval(r);','F;',false],
 ['a later offset argument is converted','var r="T;";var t=new Int8Array(3);new Uint8Array(new ArrayBuffer(8),{valueOf(){r="F;";return 0;}});eval(r);','F;',false],
 ['a site that may construct an ordinary object stays iterable','var r="T;";var C=Math.random()<2?function(){}:Int8Array;var o=new C(3);o[Symbol.iterator]=function(){r="F;";return [][Symbol.iterator]();};new Uint8Array(o);eval(r);','F;',false],
 ['a derived constructor returning an object never yields its allocation','var r="T;";class S extends Object.getPrototypeOf(Int8Array){constructor(){var s=Reflect.construct(Int8Array,[3],new.target);if(Math.random()>2)throw 0;return s;}}var t=new S();new Int8Array(t);eval(Int8Array.name==="Int8Array"?r:"F;");','T;',true],
 ['a derived constructor without super() throws a ReferenceError','var r="T;";class S extends Object{constructor(){}}try{new S();}catch(e){r=e instanceof ReferenceError?"F;":"X;";}eval(r);','F;',false],
 ['a derived constructor returning undefined without super() throws','var r="T;";class S extends Object{constructor(){return undefined;}}try{new S();}catch(e){r=e instanceof ReferenceError?"F;":"X;";}eval(r);','F;',false],
 ['one site constructing built-in and %TypedArray%-derived classes','var r="T;";function sc(base){class S extends Object.getPrototypeOf(base){constructor(...args){var a=Reflect.construct(base,args);return Reflect.construct(base,[new SharedArrayBuffer(a.byteLength)],new.target);}}return S;}var cs=[Int8Array,Uint8Array].concat([Int8Array,Uint8Array].map(sc));for(var c of cs){var t=new c(3);new Int8Array(t);}eval(Int8Array.name==="Int8Array"?r:"F;");','T;',true],
 ['a derived constructor returning a primitive throws a TypeError','var r="T;";class S extends Object{constructor(){super();return 1;}}try{new S();}catch(e){r=e instanceof TypeError?"F;":"X;";}eval(r);','F;',false],
 ['a derived constructor calling super() first throws nothing','var r="T;";class S extends Object{constructor(){super();this.x=1;return undefined;}}try{new S();}catch(e){r="F;";}eval(r);','T;',false],
 ['a return before super() throws a ReferenceError','var r="T;";class S extends Object{constructor(){if(Math.random()<2)return;super();}}try{new S();}catch(e){r=e instanceof ReferenceError?"F;":"X;";}eval(r);','F;',false],
 ['this before super() throws inside the constructor','var r="T;";class S extends Object{constructor(){try{this.x=1;}catch(e){r=e instanceof ReferenceError?"F;":"X;";}super();}}new S();eval(r);','F;',false],
 ['a second super() throws inside the constructor','var r="T;";class S extends Object{constructor(){super();try{super();}catch(e){r=e instanceof ReferenceError?"F;":"X;";}}}new S();eval(r);','F;',false],
 ['super() through an arrow function initializes this','var r="T;";class S extends Object{constructor(){var f=()=>super();f();}}try{new S();}catch(e){r="F;";}eval(r);','T;',false],
];

for(const [name,program,actual,exact]of cases)test(name,()=>{
 const sources=discovered(program);
 expect({program,sound:sources.includes(actual)}).toEqual({program,sound:true});
 if(exact)expect({program,sources}).toEqual({program,sources:[actual]});
});
