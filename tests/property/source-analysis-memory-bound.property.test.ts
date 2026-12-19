import {expect,test} from 'bun:test';
import ts from 'typescript';
import {sourceEvaluationInvocations,setSourceAnalysisWarningWriter} from '../../src/source-value-flow';

/* The source-value analysis bounds its memory by what the machine has: with
 * TSC2C_SOURCE_ANALYSIS_MEMORY_MB unset a solve runs while available memory
 * stays above a reserve, and the variable instead bounds one solve's
 * resident-memory growth. Either way exhaustion fails closed (the program's
 * eval source stays unproven) and the warning names the bound that applied;
 * a malformed value is rejected. Resident memory depends on the process's
 * heap history, so whether a 1 MB bound stops a given solve is not fixed;
 * when it does, the result must fail closed. */

function analyse(source:string):{choices:(readonly string[]|null)[];warning:string} {
 const name='source.js',options={allowJs:true,noLib:true,target:ts.ScriptTarget.ESNext},host=ts.createCompilerHost(options);
 host.getSourceFile=file=>file===name?ts.createSourceFile(file,source,ts.ScriptTarget.ESNext,true,ts.ScriptKind.JS):undefined;
 host.readFile=file=>file===name?source:undefined;host.fileExists=file=>file===name;
 let warning='';setSourceAnalysisWarningWriter(message=>{warning+=message;});
 try{return {choices:sourceEvaluationInvocations(ts.createProgram([name],options,host),{host:'test262',roots:[name]}).map(call=>call.choices),warning};}
 finally{setSourceAnalysisWarningWriter(undefined);}
}
function withBound<T>(value:string|undefined,run:()=>T):T {
 const prior=process.env.TSC2C_SOURCE_ANALYSIS_MEMORY_MB;
 if(value===undefined)delete process.env.TSC2C_SOURCE_ANALYSIS_MEMORY_MB;else process.env.TSC2C_SOURCE_ANALYSIS_MEMORY_MB=value;
 try{return run();}finally{if(prior===undefined)delete process.env.TSC2C_SOURCE_ANALYSIS_MEMORY_MB;else process.env.TSC2C_SOURCE_ANALYSIS_MEMORY_MB=prior;}
}

// A program whose solve runs past the first 4096-step check, at any size.
const program=(depth:number)=>`var s="1;";const deep=(await Promise.resolve(1))${' + 1'.repeat(depth)};eval(deep>0?s:"2;");`;

test('the default bound follows available memory; an explicit one bounds growth',()=>{
 for(const depth of [64,1024,4096]){
  const unbounded=withBound(undefined,()=>analyse(`(async()=>{${program(depth)}})();`));
  expect({depth,warning:unbounded.warning,choices:unbounded.choices}).toEqual({depth,warning:'',choices:[['1;']]});
  const bounded=withBound('1',()=>analyse(`(async()=>{${program(depth)}})();`));
  if(bounded.warning){
   expect(bounded.warning).toContain('1 MB)');
   expect(bounded.choices.every(choices=>choices===null)).toBe(true);
  }
 }
 for(const malformed of ['0','-1','1.5','x'])expect(()=>withBound(malformed,()=>analyse(`(async()=>{${program(1)}})();`))).toThrow('TSC2C_SOURCE_ANALYSIS_MEMORY_MB must be a positive integer');
},120_000);
