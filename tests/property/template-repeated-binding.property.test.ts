import {expect,test} from "bun:test";
import {finiteEvalScriptSourceGraph} from "../test262/native-host";

/* A template literal evaluates each substitution once, left to right, and
 * applies ToString to its value (ES2026 13.2.8.6). Reading a declarative
 * binding runs no code (GetBindingValue, 9.1.1.1.6), and ToString of a
 * primitive runs none either (7.1.17), so when every substitution is such a
 * read, or a literal, and every value is primitive, all reads of one
 * binding within one evaluation see the same value. The eval sources a
 * template builds then correlate those positions instead of combining each
 * read's values independently. Reads that may run code keep every
 * combination: an object substitution whose toString reassigns the
 * binding, a call between two reads, or a `with` object's getter.
 *
 * Every expected source is Node 26's for the same program. */

function sources(program:string):readonly string[]{
 const graph=finiteEvalScriptSourceGraph([{path:"/virtual/template-repeated-binding/main.js",source:program,goal:"script"}],[],"test262");
 expect({program,error:graph.error}).toEqual({program,error:null});
 return [...new Set(graph.directEvalSources.map(source=>source.source))].sort();
}

/** [name, program, the sources Node evaluates, whether the analysis must
 * find only those]. */
const cases:readonly (readonly [string,string,readonly string[],boolean])[]=[
 ["three reads of a parameter correlate","function t(name){return eval(`\"${name}:${name}:${name}\";`);}t(\"a\");t(\"b\");t(\"c\");",["\"a:a:a\";","\"b:b:b\";","\"c:c:c\";"],true],
 ["a loop's const binding correlates within each evaluation","for(const n of [\"x\",\"y\"])eval(`\"${n}${n}\";`);",["\"xx\";","\"yy\";"],true],
 ["parenthesized reads and literal substitutions correlate","function t(n){return eval(`\"${(n)}${1}${n}\";`);}t(\"p\");t(\"q\");",["\"p1p\";","\"q1q\";"],true],
 ["number values correlate through ToString","function t(n){return eval(`\"${n}-${n}\";`);}t(1);t(2.5);",["\"1-1\";","\"2.5-2.5\";"],true],
 ["an object substitution whose toString reassigns the binding keeps every combination","function t(n){var o={toString(){n=\"b\";return \"-\";}};return eval(`\"${n}${o}${n}\";`);}t(\"a\");",["\"a-b\";"],false],
 ["a call between two reads keeps every combination","function t(n){function f(){n=\"b\";return \"-\";}return eval(`\"${n}${f()}${n}\";`);}t(\"a\");",["\"a-b\";"],false],
 ["a with object's getter keeps every combination","function t(){var n=\"z\",k=0;with({get n(){return k++?\"b\":\"a\";}})return eval(`\"${n}${n}\";`);}t();",["\"ab\";"],false],
];

for(const [name,program,actual,exact]of cases)test(name,()=>{
 const found=sources(program);
 expect({program,missing:actual.filter(source=>!found.includes(source))}).toEqual({program,missing:[]});
 if(exact)expect({program,found}).toEqual({program,found:[...actual].sort()});
});

test("two bindings each read twice correlate per binding",()=>{
 const program="function t(a,b){return eval(`\"${a}${b}${a}${b}\";`);}t(\"x\",\"1\");t(\"y\",\"2\");";
 const found=sources(program);
 // Node evaluates "x1x1"; and "y2y2";. The parameters are independent, so
 // each pairing of their values may be found, but never a read of `a` (or
 // `b`) that differs from the binding's other read.
 expect({program,missing:["\"x1x1\";","\"y2y2\";"].filter(source=>!found.includes(source))}).toEqual({program,missing:[]});
 expect({program,uncorrelated:found.filter(source=>!/^"(\w)(\w)\1\2";$/.test(source))}).toEqual({program,uncorrelated:[]});
});

test("a method name interpolated into one eval per call stays one source per call",()=>{
 // The shape of staging/sm/Array/species.js: each call's eval names a
 // class after the method it calls. Independent reads would give n^3
 // sources, each analysed as its own program.
 const names=["concat","filter","map","slice","splice","flat","flatMap"];
 const program="var a,b;function test(funcName,args){eval(`class ${funcName}Class extends Array{}\\na=new ${funcName}Class(1,2);b=a[funcName](...args);b instanceof ${funcName}Class;`);}"+
  names.map(name=>`test(${JSON.stringify(name)},${name==="splice"?"[0,1]":name==="filter"||name==="map"||name==="flatMap"?"[x=>x]":"[]"});`).join("");
 const found=sources(program);
 const expected=names.map(name=>`class ${name}Class extends Array{}\na=new ${name}Class(1,2);b=a[funcName](...args);b instanceof ${name}Class;`);
 expect({found}).toEqual({found:[...expected].sort()});
});
