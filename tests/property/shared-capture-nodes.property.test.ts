import {expect,test} from 'bun:test';
import {spawnSync} from 'node:child_process';
import ts from 'typescript';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* Every capture view of one constraint set (the call phases a captured read
 * is filtered by) over sources with the same inherited phases reads one
 * shared node per cell: the node decides once whether a hidden write prunes
 * the cell and reads the cell's new atoms and edges as they arrive, so the
 * work is per (constraint set, cell) instead of per (view, cell).
 *
 * Generated programs where k closures read the end of an m-long copy chain
 * from p distinct calls, with writes to the chain's end between the calls,
 * are checked against the Node 26 reference (every evaluated source is
 * proposed) and for the phase filter (a call's reads never propose a value
 * written after the call). A 2048-row sort and reduce, whose comparator and
 * reducer reads share one region, is analysed in bounded time. */

function proposed(source:string):(readonly string[]|null)[] {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 return sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices);
}
const NODE=process.env.TSC2C_NODE_REFERENCE??'node';
function evaluated(sources:readonly string[]):unknown[][] {
 const driver='const sources=JSON.parse(require("fs").readFileSync(0,"utf8"));console.log(JSON.stringify(sources.map(source=>{const seen=[];new Function("eval",source)(value=>{seen.push(value);});return seen;})));';
 const run=spawnSync(NODE,['-e',driver],{input:JSON.stringify(sources),encoding:'utf8',maxBuffer:1<<28});
 if(run.status!==0)throw new Error(run.stderr);
 return JSON.parse(run.stdout);
}
function rng(seed:number):()=>number {let s=seed>>>0||1;return ()=>{s^=s<<13;s>>>=0;s^=s>>>17;s^=s<<5;s>>>=0;return s/4294967296;};}

// writes[t] writes `${t+1};` to the chain's end before call t (t < p) or
// after every call (t = p).
function readers(k:number,m:number,p:number,writes:readonly boolean[]):string {
 const chain=Array.from({length:m},(_,i)=>i===0?'var s0="0;";':`var s${i}=s${i-1}.length>0?s${i-1}:s${i-1};`).join('\n'),last=`s${m-1}`;
 const fns=Array.from({length:k},(_,j)=>`function r${j}(){ return ${last}; }`).join('\n');
 const runs=Array.from({length:p},(_,i)=>`function run${i}(){ return [${Array.from({length:k},(_,j)=>`r${j}()`).join(',')}]; }`).join('\n');
 const body=Array.from({length:p},(_,i)=>`${writes[i]?`${last}="${i+1};";`:''}var out${i}=run${i}();`).join('\n');
 const evals=Array.from({length:p},(_,i)=>`eval(out${i}[${i%k}]);`).join('');
 return `${chain}\n${fns}\n${runs}\n${body}\n${writes[p]?`${last}="${p+1};";`:''}\n${evals}eval(${last});`;
}

test('captured reads from several calls over a shared copy chain propose every evaluated source and no later write',()=>{
 const cases=Array.from({length:48},(_,seed)=>{
  const random=rng(seed+1),k=1+Math.floor(random()*3),m=1+Math.floor(random()*5),p=1+Math.floor(random()*3);
  return {p,source:readers(k,m,p,Array.from({length:p+1},()=>random()<0.5))};
 });
 const actuals=evaluated(cases.map(entry=>entry.source));
 for(const [index,{p,source}] of cases.entries()){
  const choices=proposed(source);
  expect({source,count:choices.length}).toEqual({source,count:p+1});
  for(const [position,value] of actuals[index]!.entries())
   expect({source,position,sound:choices[position]===null||typeof value!=='string'||choices[position]!.includes(value)}).toEqual({source,position,sound:true});
  for(let call=0;call<p;call++)for(let write=call+1;write<=p;write++)
   expect({source,call,write,later:!!choices[call]?.includes(`${write+1};`)}).toEqual({source,call,write,later:false});
 }
},600_000);

test('a 2048-row sort and reduce over captured element reads is analysed in bounded time',()=>{
 const letters='DGBEFHACIJK',n=2048;
 const rows=Array.from({length:n},(_,i)=>`{ name: '${letters[Math.floor(i*letters.length/n)]}${String(i).padStart(4,'0')}', rating: ${i%3} },`).join('\n');
 const source=`const array = [\n${rows}\n];\narray.sort((a, b) => b.rating - a.rating);
const reduced = array.reduce((acc, element) => { const letter = element.name.slice(0, 1); if (acc.slice(-1) === letter) return acc; return acc + letter; }, '');
eval(reduced.length > 0 ? "1;" : "2;");`;
 const started=performance.now(),choices=proposed(source),elapsed=performance.now()-started;
 expect(choices[0]===null||choices[0]!.includes('1;')).toBe(true);
 // One walk per view over the shared region ran past five minutes before.
 expect(elapsed).toBeLessThan(120_000);
},600_000);
