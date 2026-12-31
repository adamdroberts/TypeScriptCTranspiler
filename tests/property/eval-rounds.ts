import {mkdtemp,rm,writeFile} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {expect} from 'bun:test';
import {buildProgram,resolvePackageRoot} from '../../src/program';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';
import {nodeReferenceSync} from './node-reference';

/** The choices the analysis gives one eval site of a Script once every
 * source it proposes has been analysed, as compile's source rounds do:
 * each proposed source becomes an isolated Script given to the next round
 * as a direct or indirect evaluation, until a round proposes nothing new.
 * `site` is the call's source text. */
export async function proposedAfterRounds(source:string,site='eval(s)'):Promise<readonly string[]|null|undefined> {
 const root=await mkdtemp(join(tmpdir(),'tsc2c-eval-rounds-'));
 try{
  const entry=join(root,'main.js');await writeFile(entry,source);
  const evaluations:{source:string;entry:string;kind:'direct'|'indirect'}[]=[],seen=new Set<string>();
  for(;;){
   const roots=evaluations.map(evaluation=>evaluation.entry);
   const built=buildProgram({entry,packageRoot:resolvePackageRoot(),additionalRoots:roots,isolatedScriptRoots:roots});
   const calls=sourceEvaluationInvocations(built.program,{host:'test262',roots:[entry],evaluations});
   let added=false;
   for(const call of calls)for(const choice of call.choices??[]){
    const kind=call.direct?'direct' as const:'indirect' as const,key=kind+'\0'+choice;if(seen.has(key))continue;seen.add(key);
    const file=join(root,`eval-${seen.size}.js`);await writeFile(file,choice);evaluations.push({source:choice,entry:file,kind});added=true;
   }
   if(!added)return calls.find(call=>call.node.getSourceFile().fileName===entry&&call.node.getText()===site)?.choices;
  }
 }finally{await rm(root,{recursive:true,force:true});}
}

/** What each Script's `eval(s)` calls receive, run by the Node reference:
 * a Script whose other evals run as written. */
export function evaluatedByNode(sources:readonly string[]):string[][] {
 const script='const fs=require("node:fs"),vm=require("node:vm");const sources=JSON.parse(fs.readFileSync(0,"utf8"));fs.writeSync(1,JSON.stringify(sources.map(source=>{const seen=[];vm.runInNewContext(source.replace(/\\beval\\(s\\)/g,"check(s)"),{check:value=>{seen.push(value);}});return seen;})));';
 const reference=nodeReferenceSync(['node','-e',script],{stdin:new TextEncoder().encode(JSON.stringify(sources)),stdout:'pipe',stderr:'pipe',timeout:120_000});
 expect({exitCode:reference.exitCode,stderr:reference.stderr.toString()}).toEqual({exitCode:0,stderr:''});
 return JSON.parse(reference.stdout.toString());
}
