import {afterAll,beforeAll,expect,test} from 'bun:test';
import {evaluatedByNode,proposedAfterRounds} from './eval-rounds';

/* Iterator objects are ordinary objects (ES2026 22.1.5.3 String Iterator,
 * 23.1.5.3 Array Iterator, 24.1.5.3 Map Iterator, 24.2.6.3 Set Iterator,
 * 22.2.9.3 RegExp String Iterator, 27.1.2.1 Iterator Helper, 27.1.3.2.1.1
 * WrapForValidIteratorPrototype objects): a store or definition on one runs
 * no code. A TypedArray construction iterates such an iterator natively, so
 * the iterator becomes an object a native may hold; a later store through a
 * native value (`sample.constructor[Symbol.species] = f`, where the read may
 * give a native value) reaches it. With the iterator's property algorithm
 * left opaque, that store counted as unknown code: the object's shape became
 * unknown, a caught read of it threw an unknown value, and converting that
 * value ran unknown code over every mutable global binding. The subject is
 * the Test262 testTypedArray.js harness pattern (a concat-built constructor
 * List, a bound argument factory, a catch that extends the error message)
 * around a species test body. Each program's final eval must see only "a;". */

const subject=(iterator:string)=>`"use strict";
var s = "a;";
function isPrimitive(value) { return !value || (typeof value !== "object" && typeof value !== "function"); }
function makeArray(TA, p) { if (isPrimitive(p)) { var n = Number(p); if (!(n >= 0 && n < 9007199254740992)) return p; return Array.from({ length: n }, function() { return "0"; }); } return Array.from(p); }
var makeIterable = function makeIterable(TA, p) { var src = makeArray(TA, p); if (isPrimitive(src)) return src; var obj = {}; obj[Symbol.iterator] = function() { return ${iterator}; }; return obj; };
var body = function(TA, makeCtorArg) { let sample = new TA(makeCtorArg(1)); sample.constructor = {}; sample.constructor[Symbol.species] = function(count) { return new TA(makeCtorArg(count)); }; sample.slice(); };
var ctors = [Float64Array].concat([Float32Array]);
for (var i = 0; i < ctors.length; ++i) { var constructor = ctors[i]; var bound = makeIterable.bind(undefined, constructor); try { body(constructor, bound); } catch (e) { var t = "" + e.message; } }
eval(s);`;

const ITERATORS:readonly {name:string;iterator:string}[]=[
 {name:'Array Iterator',iterator:'src[Symbol.iterator]()'},
 {name:'String Iterator',iterator:'"00"[Symbol.iterator]()'},
 {name:'Map Iterator',iterator:'new Map([[0, 0]]).keys()'},
 {name:'Set Iterator',iterator:'new Set([0]).values()'},
 {name:'RegExp String Iterator',iterator:'"00".matchAll(/0/g)'},
 {name:'Iterator Helper',iterator:'[0].values().map(function(x) { return x; })'},
 {name:'Iterator.from wrapper',iterator:'Iterator.from({next() { return {done: true}; }})'},
];

// Before this change the analysis does not converge on four of these: it
// runs until its step budget, so a bounded budget keeps that failure short.
let budget:string|undefined;
beforeAll(()=>{budget=process.env.TSC2C_SOURCE_ANALYSIS_BUDGET;process.env.TSC2C_SOURCE_ANALYSIS_BUDGET='1000000';});
afterAll(()=>{if(budget===undefined)delete process.env.TSC2C_SOURCE_ANALYSIS_BUDGET;else process.env.TSC2C_SOURCE_ANALYSIS_BUDGET=budget;});

test('a store through a native value leaves an iterator object ordinary',async()=>{
 const sources=ITERATORS.map(entry=>subject(entry.iterator));
 expect(evaluatedByNode(sources)).toEqual(ITERATORS.map(()=>['a;']));
 const results=[];
 for(const [index,source] of sources.entries())results.push({name:ITERATORS[index]!.name,proposed:await proposedAfterRounds(source)});
 expect(results).toEqual(ITERATORS.map(entry=>({name:entry.name,proposed:['a;']})));
},1_800_000);

/* An object without [[Call]] (Array.prototype, %TypedArray%.prototype)
 * throws a TypeError when called (ES2026 7.3.13 Call step 2) and returns
 * nothing: before this change such a call returned unknown program code. */
test('calling a builtin that is not callable only throws a TypeError',async()=>{
 const calls=['Array.prototype()','Reflect.apply(Array.prototype, null, [])','Function.prototype.call.call(Array.prototype)','Object.getPrototypeOf(Int8Array).prototype()','new Array.prototype()','Reflect.construct(Array.prototype, [])'];
 const sources=calls.map(call=>`"use strict";\nvar s;\ntry { s = ${call}; } catch (e) { s = e instanceof TypeError ? "t;" : "o;"; }\neval(s);`);
 const actual=evaluatedByNode(sources);
 expect(actual).toEqual(calls.map(()=>['t;']));
 const results=[];
 for(const [index,source] of sources.entries()){const choices=await proposedAfterRounds(source);results.push({call:calls[index],covered:!!choices&&actual[index]!.every(value=>choices.includes(value))});}
 expect(results).toEqual(calls.map(call=>({call,covered:true})));
},600_000);
