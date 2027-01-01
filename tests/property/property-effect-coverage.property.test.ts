import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* The source analysis's proposals for a value must include what the program
 * computes. These generated programs apply property effects to an ordinary
 * object and an Array: [[Set]] and [[Delete]] (direct, in called functions,
 * in loops, under conditions, through `with`), defineProperty and
 * defineProperties with data and accessor descriptors, Reflect.set,
 * Reflect.defineProperty and Reflect.deleteProperty, Object.assign, the
 * integrity levels, prototype changes, aliases, spreads, Proxies, Array
 * mutators called as methods and through `call`, setters and class
 * constructors. The final eval reads a value, `in`, Object.keys,
 * Object.hasOwn, a descriptor, Object.isFrozen or the prototype. Each
 * result Node's engine gives must be among the analysis's proposals (an
 * unknown result covers everything). Partitions pin the cases an earlier
 * analysis missed: an index defined past an Array's length grows it
 * (ArrayDefineOwnProperty, ES2026 10.4.2.1), a key a native or computed
 * store may create is possibly present (OrdinaryHasProperty, 10.1.7.1),
 * and a `with` assignment is the object's [[Set]] (SetMutableBinding of an
 * object Environment Record, 9.1.1.2.5). */

function program(source:string):ts.Program {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext};
 const host=ts.createCompilerHost(options);host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;return ts.createProgram([name],options,host);
}
function oracle(source:string):string|null {
 const sources:unknown[]=[];
 const context=vm.createContext({eval:(text:unknown)=>{sources.push(text);}});
 // No `timeout` option: under Bun it leaves a watchdog that stalls later
 // long-running code in this process. Every generated program terminates.
 try{vm.runInContext(source,context);}catch{return null;}
 return typeof sources[0]==='string'?sources[0]:null;
}
const choices=(source:string):readonly string[]|null=>sourceEvaluationInvocations(program(source))[0]?.choices??null;
const covered=(text:string):void=>{
 const expected=oracle(text);
 expect({text,expected:expected!==null}).toEqual({text,expected:true});
 const admitted=choices(text);
 expect({text,covered:admitted===null||admitted.includes(expected!)}).toEqual({text,covered:true});
};

function rng(seed:number):()=>number{
 let state=seed>>>0;
 return()=>{state=(state+0x6d2b79f5)>>>0;let t=state;t=Math.imul(t^(t>>>15),t|1);t^=t+Math.imul(t^(t>>>7),t|61);return((t^(t>>>14))>>>0)/4294967296;};
}
function generator(random:()=>number){
 const pick=<T,>(items:readonly T[]):T=>items[Math.floor(random()*items.length)]!;
 const objects=['o','p'],keys=['k','m','0','1','length'];
 const value=()=>pick(['"a"','"b"','1','undefined','null','o','p','f']);
 const plain=(key:string)=>/^\d/.test(key)?'x':key;
 let serial=0;
 function statement(depth:number):string{
  const object=pick(objects),key=pick(keys),access=/^\d/.test(key)?`${object}[${key}]`:`${object}.${key}`;
  const nested=(make:()=>string)=>depth<2?make():`${access} = ${value()};`;
  const forms:readonly (()=>string)[]=[
   ()=>`${access} = ${value()};`,
   ()=>`delete ${access};`,
   ()=>`Object.defineProperty(${object}, "${key}", {value: ${value()}, writable: ${pick(['true','false'])}, configurable: ${pick(['true','false'])}, enumerable: ${pick(['true','false'])}});`,
   ()=>`Object.defineProperty(${object}, "${key}", {get() { return ${value()}; }, configurable: ${pick(['true','false'])}});`,
   ()=>`Object.defineProperty(${object}, "${key}", {set(v) { ${pick(objects)}.m = v; }, configurable: true});`,
   ()=>`Object.${pick(['freeze','seal','preventExtensions'])}(${object});`,
   ()=>`Object.setPrototypeOf(${object}, ${pick(['p','o','null','{k: "proto"}','Array.prototype'])});`,
   ()=>`Object.assign(${object}, ${pick(objects)});`,
   ()=>`Reflect.${pick(['set','deleteProperty'])}(${object}, "${key}"${random()<0.5?', '+value():''});`,
   ()=>`Reflect.defineProperty(${object}, "${key}", {value: ${value()}});`,
   ()=>`Object.defineProperties(${object}, {"${key}": {value: ${value()}, writable: true}});`,
   ()=>`var q = ${object}; q.${plain(key)} = ${value()};`,
   ()=>`${object} = ${pick(['{...o}','{...p}','Object.create(o)','Object.create(p)','[...p]','{k: "n"}','new Proxy(o, {set(t, key, v) { t[key] = "trap"; return true; }})','new Proxy(p, {})'])};`,
   ()=>`${object}.${pick(['push','pop','shift','unshift','reverse','sort','fill','copyWithin','splice'])}?.(${value()}, 0);`,
   ()=>`Array.prototype.${pick(['push','pop','reverse','fill','splice'])}.call(${object}, ${value()});`,
   ()=>`for (var key in ${object}) r += key;`,
   ()=>`r += String(${access});`,
   ()=>`with (${object}) { ${/^\d/.test(key)||key==='length'?'k':key} = ${value()}; }`,
   ()=>`${object}.h = function () { ${statement(2)} };`,
   ()=>`if (typeof ${object}.h === "function") ${object}.h();`,
   ()=>`class C${serial++} { constructor() { this.${plain(key)} = ${value()}; ${pick(objects)}.${plain(key)} = this; } }`,
   ()=>nested(()=>`function g${serial++}() { ${statement(depth+1)} }`),
   ()=>nested(()=>`(function () { ${statement(depth+1)} })();`),
   ()=>nested(()=>`if (${pick(['c','!c'])}) { ${statement(depth+1)} }`),
   ()=>nested(()=>`for (var i${depth} = 0; i${depth} < 2; i${depth}++) { ${statement(depth+1)} }`),
   ()=>nested(()=>`try { ${statement(depth+1)} } catch (e) { r += "E"; }`),
  ];
  return pick(forms)();
 }
 const read=()=>{const object=pick(objects),key=pick(keys);return pick([`String(${object}[${JSON.stringify(key)}])`,`String("${key}" in ${object})`,`Object.keys(${object}).join()`,`String(Object.hasOwn(${object}, "${key}"))`,`JSON.stringify(Object.getOwnPropertyDescriptor(${object}, "${key}"))`,`String(Object.isFrozen(${object}))`,`String(Object.getPrototypeOf(${object}) === p)`]);};
 return ():string=>{
  let text='var c = Math.random() < 2; var r = ""; var o = {k: "i"}; var p = [1]; function f() {}\n';
  const count=1+Math.floor(random()*5);
  for(let index=0;index<count;index++)text+=`try { ${statement(0)} } catch (e) { r += "T"; }\n`;
  for(const match of text.matchAll(/class (C\d+)/g))if(random()<0.7)text+=`try { new ${match[1]}(); } catch (e) { r += "T"; }\n`;
  for(const match of text.matchAll(/function (g\d+)\(\)/g))if(random()<0.7)text+=`try { ${match[1]}(); } catch (e) { r += "T"; }\n`;
  return text+`eval(${read()} + r + ";");\n`;
 };
}

test('generated property effects stay covered',()=>{
 const next=generator(rng(0x5eed));
 for(let index=0;index<600;index++){const text=next();if(oracle(text)!==null)covered(text);}
},900_000);

test('an index defined past the end grows the Array',()=>{
 for(const key of ['"1"','"3"','k','String(k)'])for(const descriptor of ['{value: 5}','{get() { return 5; }}','{set(v) {}, configurable: true}'])
  for(const read of ['String(p.length)','String(Object.hasOwn(p, "1"))','String("1" in p)','Object.keys(p).join()'])
   for(const form of ['Object.defineProperty','Reflect.defineProperty'])
    covered(`var k = Math.floor(Math.random() * 1 + 1);\nvar p = [1];\n${form}(p, ${key}, ${descriptor});\neval(${read} + ";");\n`);
 for(const store of ['p[k] = 5;','p[String(k)] = 5;','p[k + 2] = 5;'])for(const read of ['String(p.length)','String("1" in p)','String(Object.hasOwn(p, "1"))'])
  covered(`var k = Math.floor(Math.random() * 1 + 1);\nvar p = [1];\n${store}\neval(${read} + ";");\n`);
},900_000);

test('a native or computed store may create the key',()=>{
 for(const effect of ['p.push("b");','Array.prototype.push.call(p, "b");','p.unshift("b");','p.splice(1, 0, "b");','Object.assign(p, ["x", "y"]);','o[String(Math.floor(Math.random() * 1 + 1))] = 1;'])
  for(const read of ['String("1" in p)','String(Reflect.has(p, "1"))','String("1" in o)','String(p.length)'])
   covered(`var o = {};\nvar p = [1];\n${effect}\neval(${read} + ";");\n`);
},900_000);

test('a with assignment is the binding object\'s [[Set]]',()=>{
 const objects=['{k: 1}','{set k(v) { o.m = v; }}','Object.create({k: "proto"})','Object.create({set k(v) { o.m = v; }})','new Proxy({k: 1}, {set(t, key, v) { o.m = v; return true; }})','{}'];
 for(const object of objects)for(const assignment of ['k = 2;','k += 2;','k++;'])
  for(const read of ['Object.keys(o).join()','Object.keys(w).join()','String(w.k)','String(k)'])
   covered(`var k = "outer";\nvar o = {};\nvar w = ${object};\nwith (w) { ${assignment} }\neval(${read} + ";");\n`);
},900_000);

test('a deep chain of index definitions stays covered',()=>{
 const count=128;
 let text='var p = [];\n';
 for(let index=0;index<count;index++)text+=`Object.defineProperty(p, "${index}", {get() { return ${index}; }, configurable: true});\n`;
 text+='eval(String(p.length) + String(Object.hasOwn(p, "127")) + ";");\n';
 covered(text);
},900_000);
