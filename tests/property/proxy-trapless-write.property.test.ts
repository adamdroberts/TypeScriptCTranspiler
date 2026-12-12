import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* A Proxy whose handler has no set, getOwnPropertyDescriptor or
 * defineProperty trap forwards [[Set]] (and OrdinarySet's receiver steps) to
 * its target (ES2026 10.5.9, 10.5.5, 10.5.6, step 7 of each): no code runs
 * but the target's own setters. Such a write is the target's ordinary write,
 * so it leaves every unrelated object (Object.prototype here) known, and the
 * written value reaches the target or the setter. A definition through a Proxy
 * without a defineProperty trap is its target's (10.5.6 step 7). A handler that may have one
 * of those traps (or deleteProperty for a deletion) still runs it.
 *
 * Each generated program also runs here with eval captured: the analysis
 * must propose every source the program actually evaluates. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
/** The sources each eval call of the program evaluates, in call order. */
function evaluated(source:string):unknown[] {
 const seen:unknown[]=[];
 new Function('eval',source)((value:unknown)=>{seen.push(value);return undefined;});
 return seen;
}

const writes=[(q:string)=>`${q}.k="1;";`,(q:string)=>`${q}[key]="1;";`,(q:string)=>`Object.create(${q}).k="1;";`,(q:string)=>`Reflect.set(${q},"k","1;");`,
 (q:string)=>`Object.defineProperty(${q},"k",{value:"1;",writable:true,configurable:true});`,(q:string)=>`Reflect.defineProperty(new Proxy(${q},{}),key,{get(){return "1;";},configurable:true});`];
const handlers=['{}','{get(o,k,r){return Reflect.get(o,k,r);}}','Object.create(null)','{set:undefined,defineProperty:undefined}'];
const targets=['{}','{k:"0;"}','{set k(v){store.k=v;}}'];

test('a trapless Proxy write is its target\'s ordinary write',()=>{
 for(const write of writes)for(const handler of handlers)for(const target of targets){
  const source=`const key="k",store={},t=${target};const q=new Proxy(t,${handler});${write('q')}eval(store.k??t.k);for(let i=0;i<2;i++){eval(typeof Object.prototype.zz==="undefined"?"1;":"2;");}`;
  const [read,probe]=proposed(source),[actual]=evaluated(source);
  expect({source,probe}).toEqual({source,probe:['1;']});
  expect({source,read:read!==null&&read!==undefined&&(typeof actual!=='string'||read.includes(actual))}).toEqual({source,read:true});
 }
});

test('a trap that may run stays observable',()=>{
 const traps=[
  ['set','(o,k,v)','q.k="0;";'],
  ['defineProperty','(o,k,d)','q.k="0;";'],
  ['getOwnPropertyDescriptor','(o,k)','q.k="0;";'],
  ['deleteProperty','(o,k)','delete q.k;'],
 ] as const;
 for(const [trap,parameters,operation] of traps)for(const loop of [false,true]){
  const body=`${operation}eval(s);`;
  const source=`var s="1;";const t={};const q=new Proxy(t,{${trap}${parameters}{s="2;";return Reflect.${trap}(o,k${parameters.includes('v')?',v':parameters.includes('d')?',d':''});}});${loop?`for(let i=0;i<2;i++){${body}}`:body}`;
  const actual=evaluated(source);
  for(const choices of proposed(source))
   expect({source,sound:choices===null||actual.every(value=>typeof value!=='string'||choices.includes(value))}).toEqual({source,sound:true});
 }
});

test('sixty-four nested trapless Proxies forward one write',()=>{
 let proxy='t';for(let depth=0;depth<64;depth++)proxy=`new Proxy(${proxy},{})`;
 const source=`const t={};const q=${proxy};q.k="1;";eval(t.k);for(let i=0;i<2;i++){eval(typeof Object.prototype.zz==="undefined"?"1;":"2;");}`;
 expect(proposed(source)).toEqual([['1;'],['1;']]);
});
